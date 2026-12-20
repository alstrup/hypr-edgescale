// edgescale - a Hyprland tiled layout.
//
// Windows tile with Hyprland's own dwindle algorithm. Any window can be sent to the left or right
// edge, where it becomes a live miniature in a single column; clicking it tiles it again.
//
// A miniature's *client* is never resized: its real (visual) box keeps the size it had when tiled,
// only its logical box is small, and a window transformer draws the full-size image into that box.
//
// Built with -fno-access-control: we narrow CSpace's work area and drive a nested CDwindleAlgorithm.

#include "labels.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <sstream>
#include <vector>

#include <linux/input-event-codes.h>
#include <cairo/cairo.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/config/shared/animation/AnimationTree.hpp>
#include <hyprland/src/config/shared/complex/ComplexDataTypes.hpp>
#include <hyprland/src/config/values/types/StringValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/history/WindowHistoryTracker.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowEffectsController.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/algorithm/Algorithm.hpp>
#include <hyprland/src/layout/algorithm/TiledAlgorithm.hpp>
#include <hyprland/src/layout/algorithm/tiled/dwindle/DwindleAlgorithm.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/layout/supplementary/DragController.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/fullscreen/handler/FullscreenHandler.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/pointer/PointerManager.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/protocols/core/DataDevice.hpp>
#include <hyprland/src/protocols/core/Subcompositor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/ClearPassElement.hpp>
#include <hyprland/src/render/pass/RectPassElement.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/render/transformer/TransformerList.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

using namespace Layout;
using namespace Render;

namespace {

HANDLE                           g_handle = nullptr;
SP<Config::Values::CStringValue> g_cfgScale;

enum eSide { LEFT = 0, RIGHT = 1 };

constexpr std::array<double, 3>      SCALES = {0.5, 0.25, 0.125};
constexpr std::array<const char*, 3> LABELS = {"½", "¼", "⅛"};

constexpr double TAB_W = 48, TAB_MIN = 7, TAB_MAX = 16; // "send to edge" tabs, in the gap above a window
constexpr double SCALE_W = 34, SCALE_H = 24, GAP = 8; // scale buttons above a column
constexpr double LABEL_H = 38, LABEL_PAD = 7;         // text above a miniature
constexpr double ICON_W = 22;                        // the two icons at the end of a label
constexpr double PEEK_MAX = 0.75;                    // size of a peek, at most this much of the work area
constexpr double HELP_LINE = 18;                     // key guide below a column
constexpr double MIN_COLUMN = 180;                   // keeps the text readable at small scales
constexpr double MAX_COLUMN = 0.4;                   // of the work area

// The box of a window including title bar and borders
CBox fullBox(PHLWINDOW w, Desktop::View::IGeometric::eGeometricValueType type = Desktop::View::IGeometric::GEOMETRIC_CURRENT) {
    const auto RES = w->getFullWindowReservedArea();
    const CBox B   = w->geometricBox(type);
    return {B.pos() - RES.topLeft, B.size() + RES.topLeft + RES.bottomRight};
}

// ---------------------------------------------------------------- per-window view state

struct SView;
std::vector<WP<SView>> g_relisten;

struct SView {
    WP<SView>                        self;
    PHLWINDOWREF                     window;
    bool                             enabled = true;
    bool                             mini    = true;
    CBox                             from, to; // `to` is only used by miniatures, others go to their real box
    PHLANIMVAR<float>                progress;
    std::vector<CHyprSignalListener> commits;

    bool                             animating() const {
        return progress && progress->isBeingAnimated();
    }

    bool active() const {
        const auto W = window.lock();
        return enabled && W && (mini || animating()) && !Fullscreen::controller()->isFullscreen(W);
    }

    CBox displayed() const {
        const auto W   = window.lock();
        const CBox DST = mini || !W ? to : fullBox(W);
        if (!animating())
            return DST;
        const double t = progress->value();
        return {from.x + (DST.x - from.x) * t, from.y + (DST.y - from.y) * t, from.w + (DST.w - from.w) * t, from.h + (DST.h - from.h) * t};
    }

    // Maps a box given in any translated frame (monitor-local, workspace-offset, ...).
    CBox map(const CBox& box) const {
        const auto W = window.lock();
        if (!W)
            return box;
        const Vector2D OFFSET = box.pos() - W->getFullWindowBoundingBox().pos();
        const CBox     SRC    = fullBox(W);
        if (SRC.w < 1 || SRC.h < 1)
            return box;
        const CBox     DST   = displayed();
        const Vector2D SCALE = DST.size() / SRC.size();
        return {DST.pos() + (box.pos() - OFFSET - SRC.pos()) * SCALE + OFFSET, box.size() * SCALE};
    }

    void damage() const {
        if (const auto W = window.lock())
            g_pHyprRenderer->damageWindow(W);
    }

    void animateFrom(const CBox& start) {
        const auto W = window.lock();
        if (!W)
            return;
        if (!progress) {
            Animation::mgr()->createAnimation(1.F, progress, Config::animationTree()->getAnimationPropertyConfig("windowsMove"), W, AVARDAMAGE_ENTIRE);
            progress->setCallbackOnEnd(
                [ref = self](auto) {
                    if (const auto V = ref.lock())
                        V->damage();
                },
                false);
        }
        from = start;
        progress->setValueAndWarp(0.F);
        *progress = 1.F;
    }

    // Hyprland damages the real (full-size) box on commits, so miniatures need their own damage.
    void listenCommits() {
        commits.clear();
        const auto W = window.lock();
        if (!mini || !enabled || !W || !W->wlSurface() || !W->wlSurface()->resource())
            return;

        W->wlSurface()->resource()->breadthfirst(
            [this](SP<CWLSurfaceResource> s, const Vector2D&, void*) {
                commits.emplace_back(s->m_events.commit.listen([this, known = s->m_subsurfaces.size(), ref = WP<CWLSurfaceResource>(s)] {
                    damage();
                    const auto S = ref.lock();
                    if (S && S->m_subsurfaces.size() != known)
                        g_relisten.emplace_back(self); // can't rebuild the listeners from inside one
                }));
            },
            nullptr);
    }

    void disable() {
        damage();
        enabled = false;
        commits.clear();
        if (progress)
            progress->resetAllCallbacks();
        progress.reset();
        damage();
    }
};

// ---------------------------------------------------------------- transformer

class CMiniTransformer : public IWindowTransformer {
  public:
    CMiniTransformer(SP<SView> view) : m_view(view) {}

    int priority() const override {
        return 100;
    }

    bool active() const override {
        return m_view && m_view->active();
    }

    CBox transformedExtents(const CBox& box) const override {
        return active() ? m_view->map(box) : box;
    }

    SWindowTransformBuffer transform(CRenderContext& ctx, const SWindowTransformBuffer& in, const SWindowTransformContext& context) override {
        if (context.standalone || context.renderingSnapshot || !context.monitor || !in.framebuffer || !in.framebuffer->getTexture())
            return in;

        const double SCALE  = context.monitor->m_scale;
        const CBox   DST    = transformedExtents(context.currentBox).scale(SCALE);
        const CBox   CANVAS = pixelBoxForLogical(transformedExtents(context.currentBox).expand(1.0 / SCALE), SCALE);
        const CBox   SRC    = context.currentBox.copy().scale(SCALE);
        if (DST.empty() || SRC.empty() || CANVAS.empty())
            return in;

        GL::CFramebufferBindingGuard bindings{g_pHyprRenderer->glBackend()};
        auto                         state = ctx.saveDrawState();

        // Halve repeatedly first: a single bilinear step to 1/4 or 1/8 would skip texels and shimmer.
        auto     fb    = in.framebuffer;
        Vector2D size  = in.box.size();
        double   ratio = std::max(DST.w / SRC.w, DST.h / SRC.h);
        while (ratio < 0.5 - 0.01 && size.x > 8 && size.y > 8) {
            const Vector2D HALF = {std::ceil(size.x / 2), std::ceil(size.y / 2)};
            const auto     NEXT = g_pHyprRenderer->getWorkBuffer(ctx, HALF);
            if (!NEXT)
                break;
            blit(ctx, fb, NEXT, HALF, {{}, HALF});
            fb   = NEXT;
            size = HALF;
            ratio *= 2;
        }

        const auto OUT = g_pHyprRenderer->getWorkBuffer(ctx, CANVAS.size());
        if (!OUT)
            return {.framebuffer = in.framebuffer, .box = in.box, .success = false};

        // in.box covers a bit more than the window, so place it through the same mapping
        const Vector2D K = DST.size() / SRC.size();
        blit(ctx, fb, OUT, CANVAS.size(), {DST.pos() + (in.box.pos() - SRC.pos()) * K - CANVAS.pos(), in.box.size() * K});
        return {.framebuffer = OUT, .box = CANVAS};
    }

  private:
    static void blit(CRenderContext& ctx, SP<IFramebuffer> from, SP<IFramebuffer> to, const Vector2D& size, const CBox& box) {
        g_pHyprRenderer->bindFB(ctx, to);
        ctx.m_data.damage = CRegion{0, 0, (int)size.x, (int)size.y};
        ctx.m_data.fbSize = size;
        g_pHyprRenderer->setProjectionType(ctx, RPT_EXPORT);
        g_pHyprRenderer->draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
        GL::g_pHyprOpenGL->renderTexture(ctx, from->getTexture(), box, GL::CHyprOpenGLImpl::STextureRenderData{.damage = &ctx.m_data.damage, .a = 1.F});
    }

  public:
    SP<SView> m_view;
};

CMiniTransformer* transformerOf(PHLWINDOW w) {
    return w->effects().transformers()->get<CMiniTransformer>();
}

void dropTransformer(PHLWINDOW w) {
    if (const auto T = transformerOf(w)) {
        T->m_view->disable();
        w->effects().transformers()->removeInactive();
    }
}

// ---------------------------------------------------------------- layout

// The text above a miniature
struct SMiniLabel {
    CBox                                  box; // global
    labels::SLabel                        text;
    bool                                  stale = true;
    std::chrono::steady_clock::time_point read;

    // textures, valid for `key`
    std::string                           key;
    SP<ITexture>                          top, state, sub, badge;
};

struct SMini {
    SMiniLabel  label;
    WP<ITarget> target;
    SP<SView>   view;
    CBox        slot; // its place in the column; view->to differs while peeking
    Vector2D    size; // what the client was last given; frozen
    uint64_t    stamp = 0;
    double      order = 0;     // in the column, increasing
    bool        full  = false; // shown fullscreen for now, keeps its place in the column
};

// Where windows were parked, by stable window id. Outlives the layout (config changes) and, through a
// file, the plugin (updates), so that they go straight back.
struct SParked {
    int         side  = LEFT;
    double      scale = 0.25, order = 0;
    Vector2D    size;
    uint64_t    stamp = 0;
    std::string ws;
};

std::map<uint64_t, SParked> g_parked;

struct SColumn {
    std::vector<SP<SMini>> minis; // top to bottom
    double                 scale = 0.25;
    CBox                   bar; // scale buttons, global
};

enum eHit { HIT_NONE, HIT_MINI, HIT_PEEK, HIT_FULLSCREEN, HIT_SEND, HIT_SCALE };

struct SHit {
    eHit        kind = HIT_NONE;
    CBox        box;
    WP<ITarget> target;
    int         side  = LEFT;
    double      scale = 0;

    bool        operator==(const SHit& o) const {
        return kind == o.kind && box == o.box && side == o.side;
    }
};

SHit g_hover;

enum eClick { CLICK_TILE, CLICK_SWAP, CLICK_FULLSCREEN, CLICK_POP, CLICK_IGNORE };

class CEdgeTiling : public ITiledAlgorithm {
  public:
    CEdgeTiling() : m_dwindle(makeUnique<Tiled::CDwindleAlgorithm>()) {
        double s = 0.25;
        std::istringstream{std::string{g_cfgScale->value()}} >> s;
        for (auto& c : m_columns)
            c.scale = std::clamp(s, 0.05, 1.0);

        m_focus = Event::bus()->m_events.window.active.listen([this](PHLWINDOW w, Desktop::eFocusReason reason) {
            // explicitly focusing a miniature (dock, alt-tab tools, focuswindow) means it is wanted back
            constexpr uint32_t IGNORED = Desktop::FOCUS_REASON_FFM | Desktop::FOCUS_REASON_WORKSPACE_CHANGE | Desktop::FOCUS_REASON_TOGGLE_SPECIAL_WORKSPACE |
                Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE;
            if (w && reason != Desktop::FOCUS_REASON_UNKNOWN && !(reason & IGNORED)) {
                if (const auto M = findMini(w->layoutTarget()); M && !M->full)
                    restore(w->layoutTarget());
            }
        });
        s_all.push_back(this);
    }

    ~CEdgeTiling() override {
        std::erase(s_all, this);
        for (auto& c : m_columns) {
            for (auto& m : c.minis)
                release(m);
        }
    }

    // ---- tiled windows are dwindle's business

    void newTarget(SP<ITarget> t) override {
        if (repark(t))
            return;
        carve();
        m_dwindle->newTarget(t);
    }

    void movedTarget(SP<ITarget> t, std::optional<Vector2D> focal) override {
        carve();
        m_dwindle->movedTarget(t, focal);
    }

    void removeTarget(SP<ITarget> t) override {
        if (const auto M = findMini(t)) {
            const auto W  = t->window();
            const auto WS = workspace();
            for (int side : {LEFT, RIGHT}) {
                if (W && WS && std::ranges::contains(m_columns[side].minis, M))
                    g_parked[W->metadata().stableID()] = SParked{side, m_columns[side].scale, M->order, M->size, M->stamp, WS->addressableName()};
            }
            takeMini(t);
            release(M);
            recalculate();
            return;
        }
        carve();
        m_dwindle->removeTarget(t);
    }

    void resizeTarget(const Vector2D& d, SP<ITarget> t, eRectCorner corner) override {
        if (findMini(t))
            return;
        carve();
        m_dwindle->resizeTarget(d, t, corner);
    }

    void swapTargets(SP<ITarget> a, SP<ITarget> b) override {
        // a miniature can't trade places, tile it first
        for (const auto& t : {a, b}) {
            if (findMini(t))
                restore(t);
        }
        carve();
        m_dwindle->swapTargets(a, b);
    }

    void moveTargetInDirection(SP<ITarget> t, Math::eDirection dir, bool silent) override {
        if (findMini(t))
            return;
        carve();
        m_dwindle->moveTargetInDirection(t, dir, silent);
    }

    SP<ITarget> getNextCandidate(SP<ITarget> old) override {
        const auto W = recentTiled(old);
        return W ? W->layoutTarget() : nullptr;
    }

    std::optional<Vector2D> predictSizeForNewTarget() override {
        carve();
        return m_dwindle->predictSizeForNewTarget();
    }

    void recalculate(eRecalculateReason reason = RECALCULATE_REASON_UNKNOWN) override {
        if (!m_parent || !m_parent->space())
            return;
        carve();
        m_dwindle->recalculate(reason); // also handles fullscreen
        if (!Fullscreen::controller()->hasFullscreen(m_parent->space()->workspace(), true))
            placeMinis();
    }

    Config::ErrorResult layoutMsg(const std::string_view& sv) override {
        std::istringstream in{std::string{sv}};
        std::string        cmd, arg;
        in >> cmd >> arg;

        if (cmd == "left" || cmd == "right") {
            const auto W = Desktop::focusState()->window();
            if (W && tiled(W->layoutTarget()))
                minimize(W->layoutTarget(), cmd == "left" ? LEFT : RIGHT);
            return {};
        }
        if (cmd == "restore") {
            do {
                SP<SMini> last;
                for (const auto& c : m_columns) {
                    for (const auto& m : c.minis) {
                        if (!last || m->stamp > last->stamp)
                            last = m;
                    }
                }
                if (!last)
                    break;
                restore(last->target.lock());
            } while (arg == "all");
            return {};
        }
        if (cmd == "scale") {
            double s = 0;
            if ((arg != "left" && arg != "right") || !(in >> s) || s < 0.05 || s > 1)
                return Config::configError("edgescale: usage: scale left|right 0.05-1", Config::eConfigErrorLevel::ERROR, Config::eConfigErrorCode::INVALID_ARGUMENT);
            setScale(arg == "left" ? LEFT : RIGHT, s);
            return {};
        }
        carve();
        return m_dwindle->layoutMsg(sv);
    }

    // ---- miniatures

    void minimize(SP<ITarget> t, int side) {
        const auto W = t ? t->window() : nullptr;
        if (!W || !tiled(t) || Fullscreen::controller()->isFullscreen(W))
            return;

        const CBox START   = shownBox(W);
        const bool FOCUSED = Desktop::focusState()->window() == W;
        const auto m       = makeMini(t);

        auto& minis = m_columns[side].minis;
        m->order    = minis.empty() ? 0 : minis.back()->order + 1;
        minis.push_back(m);
        carve();
        m_dwindle->removeTarget(t);
        placeMinis();

        activate(m, START);
        if (FOCUSED) {
            if (const auto NEXT = recentTiled(t))
                Desktop::focusState()->fullWindowFocus(NEXT, Desktop::FOCUS_REASON_OTHER);
        }
    }

    void restore(SP<ITarget> t) {
        if (const auto M = findMini(t); M && M->full)
            Fullscreen::controller()->setFullscreenMode(t->window(), Fullscreen::FSMODE_NONE);
        const auto M = takeMini(t);
        const auto W = t ? t->window() : nullptr;
        if (!M || !W)
            return;

        const auto VIEW  = M->view;
        const CBox START = VIEW->displayed();
        VIEW->damage();
        VIEW->commits.clear();
        W->setInputBlocked(Desktop::View::FOCUS_BLOCK_MONOCLE_INACTIVE, false);

        carve();
        m_dwindle->newTarget(t);
        placeMinis();

        // the client gets its final size once, the way there is only drawn
        t->warpPositionSize();
        VIEW->mini = false;
        VIEW->animateFrom(START);
        damageAll();

        if (Desktop::focusState()->window() != W)
            Desktop::focusState()->fullWindowFocus(W, Desktop::FOCUS_REASON_OTHER);
    }

    // Straight from the column, so that nothing is retiled. onFullscreen() takes it back.
    void fullscreen(SP<ITarget> t) {
        const auto M = findMini(t);
        const auto W = t ? t->window() : nullptr;
        if (!M || !W)
            return;
        if (peeked())
            peek(nullptr);
        M->full = true;
        W->setInputBlocked(Desktop::View::FOCUS_BLOCK_MONOCLE_INACTIVE, false);
        Desktop::focusState()->fullWindowFocus(W, Desktop::FOCUS_REASON_OTHER);
        Fullscreen::controller()->setFullscreenMode(W, Fullscreen::FSMODE_FULLSCREEN);
        if (M->full && !Fullscreen::controller()->isFullscreen(W))
            onFullscreen(W); // refused
    }

    void onFullscreen(PHLWINDOW w) {
        const auto M = findMini(w->layoutTarget());
        if (!M || !M->full || Fullscreen::controller()->isFullscreen(w))
            return;
        M->full = false;
        w->setInputBlocked(Desktop::View::FOCUS_BLOCK_MONOCLE_INACTIVE, true);
        carve();
        placeMinis();
        // Hyprland drops transformers that are inactive, as ours was
        if (!transformerOf(w))
            w->effects().transformers()->emplace<CMiniTransformer>(M->view);
        if (const auto MON = w->m_monitor.lock())
            M->view->animateFrom(MON->logicalBox());
        M->view->listenCommits();
        damageAll();
        m_refocus = true; // the windows that were below it can't take the focus yet
    }

    // Called before each frame
    void refocus() {
        if (!std::exchange(m_refocus, false))
            return;
        const auto W = Desktop::focusState()->window();
        if (W && !findMini(W->layoutTarget()))
            return;
        if (const auto NEXT = recentTiled(nullptr))
            Desktop::focusState()->fullWindowFocus(NEXT, Desktop::FOCUS_REASON_OTHER);
    }

    // Floating above everything and on all workspaces, set up like Omarchy's "pop" so its key undoes it
    void pop(SP<ITarget> t) {
        const auto W   = t ? t->window() : nullptr;
        const auto MON = W ? W->m_monitor.lock() : nullptr;
        if (!findMini(t) || !MON)
            return;
        namespace A = Config::Actions;
        const Vector2D MAX = MON->logicalBox().size() * 0.9;
        A::floatWindow(A::TOGGLE_ACTION_ENABLE, W); // takes it out of the column
        A::resize({std::min(1300.0, MAX.x), std::min(900.0, MAX.y)}, false, W);
        A::center(W);
        A::pinWindow(A::TOGGLE_ACTION_ENABLE, W);
        A::alterZOrder("top", W);
        A::tag("+pop", W);
        Desktop::focusState()->fullWindowFocus(W, Desktop::FOCUS_REASON_OTHER);
    }

    // Trades places with the closest tiled window; nothing else moves.
    void swapWithClosest(SP<ITarget> t) {
        const auto M = findMini(t);
        const auto W = t ? t->window() : nullptr;
        if (!M || !W)
            return;
        const auto OTHER = closestTiled(M->slot);
        if (!OTHER) {
            restore(t);
            return;
        }

        const auto VIEW        = M->view;
        const CBox START       = VIEW->displayed();
        const CBox OTHER_START = shownBox(OTHER->window());
        VIEW->damage();
        VIEW->commits.clear();
        W->setInputBlocked(Desktop::View::FOCUS_BLOCK_MONOCLE_INACTIVE, false);

        const auto PARKED = makeMini(OTHER);
        PARKED->order     = M->order;
        for (auto& c : m_columns)
            std::ranges::replace(c.minis, M, PARKED);

        carve();
        m_dwindle->swapTargets(OTHER, t);
        m_dwindle->recalculate();
        placeMinis();

        t->warpPositionSize(); // as in restore()
        VIEW->mini = false;
        VIEW->animateFrom(START);
        activate(PARKED, OTHER_START);

        Desktop::focusState()->fullWindowFocus(W, Desktop::FOCUS_REASON_OTHER);
    }

    void setScale(int side, double scale) {
        m_columns[side].scale = scale;
        recalculate();
        damageAll();
    }

    bool tiled(SP<ITarget> t) const {
        return t && m_dwindle->getNodeFromTarget(t);
    }

    bool isMini(SP<ITarget> t) const {
        return !!findMini(t);
    }

    PHLWORKSPACE workspace() const {
        return m_parent && m_parent->space() ? m_parent->space()->workspace() : nullptr;
    }

    static CEdgeTiling* on(PHLWORKSPACE ws) {
        for (auto* l : s_all) {
            if (ws && l->workspace() == ws)
                return l;
        }
        return nullptr;
    }

    struct STab {
        CBox        box;
        int         side = LEFT;
        bool        outside = true; // false: there is no gap to put it in, so it lies on the window
        PHLWINDOW   window;
    };

    // The tabs of all tiled windows that are at rest (not flying in from an edge)
    std::vector<STab> tabs() const {
        std::vector<STab> out;
        const auto        WS  = workspace();
        const auto        MON = WS ? WS->m_monitor.lock() : nullptr;
        if (!MON || !WS->visible() || WS->type() == Workspace::eWorkspaceType::SPECIAL || Fullscreen::controller()->hasFullscreen(WS))
            return out;

        static auto  PGAPS = CConfigValue<Config::IComplexConfigValue>("general:gaps_in");
        const auto*  G     = static_cast<Config::CCssGapData*>(PGAPS.ptr());
        const double INNER = G ? G->m_top + G->m_bottom : 0;
        const CBox   USABLE = MON->logicalBoxMinusReserved();
        const double OUTER  = m_full.y - USABLE.y;
        const double BOTTOM = USABLE.y + USABLE.h - m_full.y - m_full.h;

        for (const auto& n : m_dwindle->m_dwindleNodesData) {
            const auto T = n && !n->isNode ? n->pTarget.lock() : nullptr;
            const auto W = T ? T->window() : nullptr;
            if (!W || !W->mapped())
                continue;
            if (const auto TF = transformerOf(W); TF && TF->active())
                continue;
            const CBox   B    = fullBox(W);
            const CBox   CELL = T->position();
            const bool   FIRST = std::abs(CELL.y - m_full.y) < 2;
            const bool   LAST  = std::abs(CELL.y + CELL.h - m_full.y - m_full.h) < 2;
            const double TW    = std::min(TAB_W, B.w / 2 - 2);

            const auto   ADD = [&](double room, bool below) {
                const bool   OUT = room >= TAB_MIN;
                const double H   = OUT ? std::min(room, TAB_MAX) : TAB_MAX;
                const double Y   = below ? B.y + B.h - (OUT ? 0 : H) : B.y - (OUT ? H : 0);
                out.push_back({CBox{B.x, Y, TW, H}.round(), LEFT, OUT, W});
                out.push_back({CBox{B.x + B.w - TW, Y, TW, H}.round(), RIGHT, OUT, W});
            };
            // Always above the window; below it only at the bottom of the screen, so that tabs
            // between stacked windows always belong to the lower one.
            ADD(FIRST ? OUTER : INNER, false);
            if (LAST)
                ADD(BOTTOM, true);
        }
        return out;
    }

    static CBox scaleBox(const SColumn& c, size_t i) {
        return {c.bar.x + i * SCALE_W, c.bar.y, SCALE_W - 2, SCALE_H};
    }

    static CBox iconBox(const SMini& m, eHit kind) {
        const auto& B = m.label.box;
        return {B.x + B.w - ICON_W * (kind == HIT_PEEK ? 2 : 1) - 2, B.y, ICON_W, B.h};
    }

    // Shows a miniature larger, until the pointer leaves its place in the column
    void peek(SP<ITarget> t) {
        m_peek = findMini(t);
        placeMinis();
        damageAll();
    }

    SP<SMini> peeked() const {
        return m_peek.lock();
    }

    void leavePeek(const Vector2D& pos) {
        const auto M = peeked();
        if (!M)
            return;
        const CBox& A = M->label.box;
        if (CBox{A.x, A.y, A.w, M->slot.y + M->slot.h - A.y}.expand(2).containsPoint(pos))
            return;
        peek(nullptr);
    }

    SHit hit(const Vector2D& pos) const {
        for (int side : {LEFT, RIGHT}) {
            const auto& C = m_columns[side];
            for (const auto& m : C.minis) {
                for (const auto KIND : {HIT_PEEK, HIT_FULLSCREEN}) {
                    if (const CBox B = iconBox(*m, KIND); B.containsPoint(pos))
                        return {.kind = KIND, .box = B, .target = m->target, .side = side};
                }
                if (m->slot.containsPoint(pos) || m->label.box.containsPoint(pos))
                    return {.kind = HIT_MINI, .box = m->slot, .target = m->target, .side = side};
            }
            if (C.minis.empty())
                continue;
            for (size_t i = 0; i < SCALES.size(); ++i) {
                if (const CBox B = scaleBox(C, i); B.containsPoint(pos))
                    return {.kind = HIT_SCALE, .box = B, .side = side, .scale = SCALES[i]};
            }
        }
        for (const auto& t : tabs()) {
            if (t.box.containsPoint(pos))
                return {.kind = HIT_SEND, .box = t.box, .target = t.window->layoutTarget(), .side = t.side};
        }
        return {};
    }

    void act(const SHit& h, eClick click) {
        switch (h.kind) {
            case HIT_MINI:
                switch (click) {
                    case CLICK_TILE: restore(h.target.lock()); break;
                    case CLICK_SWAP: swapWithClosest(h.target.lock()); break;
                    case CLICK_FULLSCREEN: fullscreen(h.target.lock()); break;
                    case CLICK_POP: pop(h.target.lock()); break;
                    default: break;
                }
                break;
            case HIT_PEEK: peek(peeked() && peeked()->target == h.target ? nullptr : h.target.lock()); break;
            case HIT_FULLSCREEN: fullscreen(h.target.lock()); break;
            case HIT_SEND: minimize(h.target.lock(), h.side); break;
            case HIT_SCALE: setScale(h.side, h.scale); break;
            default: break;
        }
    }

    std::array<SColumn, 2> m_columns;

  private:
    struct SMeasure {
        double width = 0, factor = 1; // factor: extra shrink when a column would overflow
    };

    SMeasure measure(const SColumn& c, const CBox& full) const {
        double w = 0, h = 0;
        for (const auto& m : c.minis) {
            w = std::max(w, m->size.x * c.scale);
            h += m->size.y * c.scale;
        }
        const double ROOM = full.h - SCALE_H - (GAP + LABEL_H) * c.minis.size();
        const double F    = std::min({1.0, ROOM / std::max(h, 1.0), full.w * MAX_COLUMN / std::max(w, 1.0)});
        return {.width = std::max({w * F, SCALE_W * SCALES.size(), std::min(MIN_COLUMN, full.w * MAX_COLUMN)}), .factor = std::max(F, 0.01)};
    }

    // Takes the columns out of the work area, so dwindle tiles what is left.
    void carve() {
        if (!m_parent || !m_parent->space())
            return;
        m_dwindle->m_parent = m_parent;

        const auto SPACE = m_parent->space();
        SPACE->recheckWorkArea();
        m_full    = SPACE->workArea();
        CBox area = m_full;
        for (int side : {LEFT, RIGHT}) {
            if (m_columns[side].minis.empty())
                continue;
            const double W = measure(m_columns[side], m_full).width + GAP;
            area.w -= W;
            if (side == LEFT)
                area.x += W;
        }
        SPACE->m_workArea = area.round();
    }

    void placeMinis() {
        for (int side : {LEFT, RIGHT}) {
            auto& c = m_columns[side];
            if (c.minis.empty())
                continue;

            const auto   M    = measure(c, m_full);
            const double X    = side == LEFT ? m_full.x : m_full.x + m_full.w - M.width;
            const double BARW = SCALE_W * SCALES.size();
            c.bar             = CBox{X + (M.width - BARW) / 2, m_full.y, BARW, SCALE_H}.round();

            double y = m_full.y + SCALE_H + GAP;
            for (const auto& m : c.minis) {
                const Vector2D SIZE = m->size * c.scale * M.factor;
                m->label.box        = CBox{X, y, M.width, LABEL_H - 2}.round();
                y += LABEL_H;
                m->slot             = CBox{X + (M.width - SIZE.x) / 2, y, SIZE.x, SIZE.y}.round();
                place(m, m == peeked() ? peekBox(*m, side, M.width) : m->slot);
                y += SIZE.y + GAP;
            }
        }
    }

    // Beside the column, level with the miniature
    CBox peekBox(const SMini& m, int side, double column) const {
        const double   F    = std::min({1.0, (m_full.w - column) * PEEK_MAX / m.size.x, m_full.h * PEEK_MAX / m.size.y});
        const Vector2D SIZE = m.size * F;
        const double   X    = side == LEFT ? m_full.x + column + GAP : m_full.x + m_full.w - column - GAP - SIZE.x;
        const double   Y    = std::clamp(m.label.box.y, m_full.y, std::max(m_full.y, m_full.y + m_full.h - SIZE.y));
        return CBox{X, Y, SIZE.x, SIZE.y}.round();
    }

    void place(const SP<SMini>& m, const CBox& shown) {
        const auto T = m->target.lock();
        if (!T || !T->window())
            return;

        // Park the full-size box as close as possible to the miniature but inside the work area,
        // so the surface stays "on" this monitor and keeps receiving frame callbacks.
        CBox real = {shown.middle() - m->size / 2, m->size};
        real.x    = std::clamp(real.x, m_full.x, std::max(m_full.x, m_full.x + m_full.w - real.w));
        real.y    = std::clamp(real.y, m_full.y, std::max(m_full.y, m_full.y + m_full.h - real.h));

        auto&      v   = *m->view;
        const CBox OLD = v.displayed();
        v.damage();
        v.to = shown;
        T->setPositionGlobal(STargetBox{.logicalBox = shown, .visualBox = real.round()});
        T->warpPositionSize();
        if (!OLD.empty() && OLD != shown)
            v.animateFrom(OLD);
        v.damage();
    }

    // Takes a window back to where it was parked, if this layout was only just (re)created
    bool repark(const SP<ITarget>& t) {
        const auto W  = t ? t->window() : nullptr;
        const auto WS = workspace();
        const auto IT = W ? g_parked.find(W->metadata().stableID()) : g_parked.end();
        if (IT == g_parked.end())
            return false;
        const SParked P = IT->second;
        g_parked.erase(IT);
        if (!WS || WS->addressableName() != P.ws || !W->mapped() || std::chrono::steady_clock::now() - m_created > std::chrono::milliseconds(500))
            return false;

        const auto M = makeMini(t);
        M->size      = P.size;
        M->order     = P.order;
        M->stamp     = P.stamp;
        s_clock      = std::max(s_clock, P.stamp);
        auto& c      = m_columns[P.side];
        c.scale      = P.scale;
        c.minis.insert(std::ranges::find_if(c.minis, [&](const auto& o) { return o->order > P.order; }), M);
        carve();
        placeMinis();
        activate(M, M->slot);
        if (Fullscreen::controller()->isFullscreen(W)) {
            M->full = true;
            W->setInputBlocked(Desktop::View::FOCUS_BLOCK_MONOCLE_INACTIVE, false);
        } else
            m_refocus = true;
        return true;
    }

    static CBox shownBox(PHLWINDOW w) {
        const auto TF = transformerOf(w);
        return TF && TF->active() ? TF->m_view->displayed() : fullBox(w);
    }

    static SP<SMini> makeMini(SP<ITarget> t) {
        const auto W = t->window();
        dropTransformer(W);
        auto m          = makeShared<SMini>();
        m->target       = t;
        m->size         = fullBox(W, Desktop::View::IGeometric::GEOMETRIC_GOAL).size();
        m->stamp        = ++s_clock;
        m->view         = makeShared<SView>();
        m->view->self   = m->view;
        m->view->window = W;
        return m;
    }

    // To be called once it has its place
    void activate(const SP<SMini>& m, const CBox& start) {
        const auto W = m->view->window.lock();
        W->effects().transformers()->emplace<CMiniTransformer>(m->view);
        m->view->animateFrom(start);
        m->view->listenCommits();
        // Keeps it out of hit testing and directional focus. Clicks on it are handled by us.
        W->setInputBlocked(Desktop::View::FOCUS_BLOCK_MONOCLE_INACTIVE, true);
        damageAll();
    }

    // Smallest gap between the boxes; among equals, the one whose centre is nearest
    SP<ITarget> closestTiled(const CBox& box) const {
        SP<ITarget>               best;
        std::pair<double, double> bestDist;
        for (const auto& n : m_dwindle->m_dwindleNodesData) {
            const auto T = n && !n->isNode ? n->pTarget.lock() : nullptr;
            if (!T || !T->window())
                continue;
            const CBox                      B  = T->position();
            const double                    DX = std::max({0.0, B.x - box.x - box.w, box.x - B.x - B.w});
            const double                    DY = std::max({0.0, B.y - box.y - box.h, box.y - B.y - B.h});
            const std::pair<double, double> DIST{std::round(std::hypot(DX, DY)), B.middle().distance(box.middle())};
            if (!best || DIST < bestDist) {
                best     = T;
                bestDist = DIST;
            }
        }
        return best;
    }

    void release(const SP<SMini>& m) {
        m->view->disable();
        if (const auto W = m->view->window.lock()) {
            W->setInputBlocked(Desktop::View::FOCUS_BLOCK_MONOCLE_INACTIVE, false);
            W->effects().transformers()->removeInactive();
        }
        damageAll();
    }

    void damageAll() const {
        const auto WS = workspace();
        if (const auto MON = WS ? WS->m_monitor.lock() : nullptr)
            g_pHyprRenderer->damageMonitor(MON);
    }

    SP<SMini> findMini(const SP<ITarget>& t) const {
        for (const auto& c : m_columns) {
            for (const auto& m : c.minis) {
                if (t && m->target == t)
                    return m;
            }
        }
        return nullptr;
    }

    SP<SMini> takeMini(const SP<ITarget>& t) {
        const auto M = findMini(t);
        if (M) {
            for (auto& c : m_columns)
                std::erase(c.minis, M);
        }
        return M;
    }

    PHLWINDOW recentTiled(const SP<ITarget>& except) const {
        for (const auto& ref : Desktop::History::windowTracker()->fullHistory() | std::views::reverse) {
            const auto W = ref.lock();
            if (W && W->layoutTarget() != except && tiled(W->layoutTarget()))
                return W;
        }
        for (const auto& n : m_dwindle->m_dwindleNodesData) {
            const auto T = n && !n->isNode ? n->pTarget.lock() : nullptr;
            if (T && T != except && T->window())
                return T->window();
        }
        return nullptr;
    }

    UP<Tiled::CDwindleAlgorithm>     m_dwindle;
    CBox                             m_full;
    WP<SMini>                        m_peek;
    bool                             m_refocus = false;
    std::chrono::steady_clock::time_point m_created = std::chrono::steady_clock::now();
    CHyprSignalListener              m_focus;

    static inline uint64_t                  s_clock = 0;
    static inline std::vector<CEdgeTiling*> s_all;
};

// ---------------------------------------------------------------- drawing the controls

std::map<std::pair<std::string, int>, SP<ITexture>> g_labels;
std::set<void*>                                     g_drawn; // windows whose tabs were drawn this frame
bool                                                g_inWindows = false;

// Icons are drawn here, as fonts differ too much; used in place of a button's text
constexpr const char* ICON_PEEK       = "icon:peek";
constexpr const char* ICON_FULLSCREEN = "icon:fullscreen";

SP<ITexture> iconTexture(const std::string& icon, int px) {
    const auto SURFACE = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
    const auto CR      = cairo_create(SURFACE);
    cairo_scale(CR, px / 12.0, px / 12.0); // a 12x12 grid
    cairo_set_source_rgba(CR, 1, 1, 1, 1);
    cairo_set_line_width(CR, 1.5);
    cairo_set_line_cap(CR, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(CR, CAIRO_LINE_JOIN_ROUND);
    if (icon == ICON_PEEK) {
        cairo_arc(CR, 5, 5, 3.6, 0, 2 * M_PI);
        cairo_move_to(CR, 7.8, 7.8);
        cairo_line_to(CR, 11, 11);
    } else {
        for (const auto& [x, y] : {std::pair{1, 1}, {11, 1}, {11, 11}, {1, 11}}) { // four corners
            const double DX = x < 6 ? 3 : -3, DY = y < 6 ? 3 : -3;
            cairo_move_to(CR, x + DX, y);
            cairo_line_to(CR, x, y);
            cairo_line_to(CR, x, y + DY);
        }
    }
    cairo_stroke(CR);
    cairo_surface_flush(SURFACE);
    auto tex = g_pHyprRenderer->createTexture(SURFACE);
    cairo_destroy(CR);
    cairo_surface_destroy(SURFACE);
    return tex;
}

SP<ITexture> textOrIcon(const std::string& text, int px, CHyprColor color = CHyprColor(1, 1, 1, 1), int width = 0, int weight = 400) {
    return text.starts_with("icon:") ? iconTexture(text, px) : g_pHyprRenderer->renderText(text, color, px, false, "", width, weight);
}

void drawButton(CRenderContext& ctx, PHLMONITOR mon, const CBox& global, const Vector2D& offset, const char* label, bool hovered, bool selected, double pt = 12) {
    const double SCALE = mon->m_scale;
    CBox         box   = global.copy().translate(offset - mon->m_position).scale(SCALE).round();

    CRectPassElement::SRectData rect;
    rect.box   = box;
    rect.round = (int)std::round(std::min(5.0, global.h / 3) * SCALE);
    rect.color = selected ? CHyprColor(0.25, 0.45, 0.85, hovered ? 1.0 : 0.85) : hovered ? CHyprColor(0.30, 0.50, 0.90, 0.95) : CHyprColor(0.32, 0.34, 0.40, 0.80);
    g_pHyprRenderer->addPassElement(ctx, makeUnique<CRectPassElement>(rect));

    const int PT  = (int)std::round(pt * SCALE);
    auto&     tex = g_labels[{label, PT}];
    if (!tex)
        tex = textOrIcon(label, PT);
    if (!tex || tex->m_size.x < 1)
        return;

    CTexPassElement::SRenderData t;
    t.tex = tex;
    t.box = CBox{box.pos() + (box.size() - tex->m_size) / 2, tex->m_size}.round();
    t.a   = hovered || selected ? 1.F : 0.9F;
    g_pHyprRenderer->addPassElement(ctx, makeUnique<CTexPassElement>(std::move(t)));
}

bool hovered(eHit kind, const CBox& box) {
    return g_hover.kind == kind && g_hover.box == box;
}

void drawTab(CRenderContext& ctx, PHLMONITOR mon, const CEdgeTiling::STab& t) {
    drawButton(ctx, mon, t.box, t.window->m_workspace->m_renderOffset->value(), t.side == LEFT ? "◀" : "▶", hovered(HIT_SEND, t.box), false,
               std::clamp(t.box.h * 0.85, 6.0, 12.0));
}

// Tabs lie outside of their window, so Hyprland's window damage doesn't cover them
std::map<PHLMONITORREF, std::vector<CBox>> g_tabBoxes;

void damageTabs(PHLMONITOR mon) {
    std::vector<CBox> now;
    for (const auto& ws : {mon->m_activeWorkspace, mon->m_activeSpecialWorkspace}) {
        if (const auto* L = CEdgeTiling::on(ws)) {
            for (const auto& t : L->tabs())
                now.push_back(t.box);
        }
    }
    auto& last = g_tabBoxes[mon];
    if (last == now)
        return;
    for (const auto* list : {&last, &now}) {
        for (const auto& b : *list)
            g_pHyprRenderer->damageBox(b.copy().expand(2));
    }
    last = now;
}

// ---- labels

labels::CRules g_rules{EDGESCALE_LABELS};

// Titles announce their changes, but what runs in a terminal has to be looked up now and then.
void refreshLabels(PHLMONITOR mon) {
    const auto NOW = std::chrono::steady_clock::now();
    for (const auto& ws : {mon->m_activeWorkspace, mon->m_activeSpecialWorkspace}) {
        const auto* L = CEdgeTiling::on(ws);
        if (!L)
            continue;
        for (const auto& c : L->m_columns) {
            for (const auto& m : c.minis) {
                const auto W = m->view->window.lock();
                auto&      l = m->label;
                if (!W || (!l.stale && NOW - l.read < std::chrono::seconds(2)))
                    continue;
                l.stale = false;
                l.read  = NOW;
                for (const auto& err : g_rules.refresh())
                    HyprlandAPI::addNotification(g_handle, "[edgescale] labels.conf " + err, CHyprColor{1.0, 0.6, 0.2, 1.0}, 8000);
                auto text = g_rules.label(W->metadata().appID(), W->metadata().title(), W->backend().pid());
                if (text == l.text)
                    continue;
                l.text = std::move(text);
                g_pHyprRenderer->damageBox(l.box);
            }
        }
    }
}

void drawTexture(CRenderContext& ctx, const SP<ITexture>& tex, const Vector2D& pos) {
    if (!tex || tex->m_size.x < 1)
        return;
    CTexPassElement::SRenderData t;
    t.tex = tex;
    t.box = CBox{pos, tex->m_size}.round();
    g_pHyprRenderer->addPassElement(ctx, makeUnique<CTexPassElement>(std::move(t)));
}

void drawLabel(CRenderContext& ctx, PHLMONITOR mon, SMiniLabel& l, const Vector2D& offset) {
    if (l.box.empty() || l.text.top.empty())
        return;
    const double      SCALE = mon->m_scale;
    const CBox        BOX   = l.box.copy().translate(offset - mon->m_position).scale(SCALE).round();
    const double      PAD   = LABEL_PAD * SCALE;

    const std::string KEY = std::format("{}\n{}\n{}\n{}\n{}\n{}", l.text.top, l.text.sub, l.text.badge, (int)l.text.state, BOX.w, SCALE);
    static const std::array<std::pair<const char*, CHyprColor>, 5> STATES = {{
        {"", CHyprColor(0, 0, 0, 0)},
        {"working", CHyprColor(0.50, 0.70, 1.00, 1)},
        {"ready", CHyprColor(0.45, 0.85, 0.50, 1)},
        {"needs you", CHyprColor(1.00, 0.70, 0.25, 1)},
        {"failed", CHyprColor(1.00, 0.45, 0.42, 1)},
    }};
    const auto& [WORD, COLOR] = STATES[l.text.state];
    if (l.key != KEY) {
        const auto TEXT = [&](const std::string& s, double px, CHyprColor color, double width, int weight) -> SP<ITexture> {
            return s.empty() ? nullptr : g_pHyprRenderer->renderText(s, color, (int)std::round(px * SCALE), false, "", std::max(1, (int)width), weight);
        };
        const double ROOM = BOX.w - PAD - (2 * ICON_W + 4) * SCALE;
        l.badge           = TEXT(l.text.badge, 11, CHyprColor(1, 1, 1, 1), ROOM / 3, 700);
        l.top             = TEXT(l.text.top, 13, CHyprColor(1, 1, 1, 1), ROOM - (l.badge ? l.badge->m_size.x + 2 * PAD : 0), 700);
        l.state           = TEXT(WORD, 11, COLOR, ROOM, 700);
        l.sub             = TEXT(l.text.sub, 11, CHyprColor(0.74, 0.77, 0.83, 1), ROOM - (l.state ? l.state->m_size.x + PAD : 0), 400);
        l.key             = KEY;
    }

    const auto RECT = [&](const CBox& box, CHyprColor color, double round) {
        CRectPassElement::SRectData rect;
        rect.box   = box;
        rect.round = (int)std::round(round);
        rect.color = color;
        g_pHyprRenderer->addPassElement(ctx, makeUnique<CRectPassElement>(rect));
    };
    RECT(BOX, l.text.state == labels::AGENT_NEEDS_YOU ? CHyprColor(0.36, 0.22, 0.04, 0.95) : CHyprColor(0.10, 0.11, 0.14, 0.88), 5 * SCALE);
    if (l.text.state != labels::AGENT_NONE)
        RECT(CBox{BOX.x, BOX.y, 3 * SCALE, BOX.h}.round(), COLOR, SCALE);

    const double TOPH = l.top ? l.top->m_size.y : 0, SUBH = l.sub ? l.sub->m_size.y : l.state ? l.state->m_size.y : 0;
    const double Y = BOX.y + (BOX.h - TOPH - SUBH) / 2;
    drawTexture(ctx, l.top, {BOX.x + PAD, Y});
    drawTexture(ctx, l.state, {BOX.x + PAD, Y + TOPH});
    drawTexture(ctx, l.sub, {BOX.x + PAD + (l.state ? l.state->m_size.x + PAD : 0), Y + TOPH});
    if (l.badge) {
        const Vector2D SIZE = l.badge->m_size;
        const CBox     PILL = CBox{BOX.x + BOX.w - (2 * ICON_W + 4) * SCALE - SIZE.x - PAD, Y + (TOPH - SIZE.y) / 2, SIZE.x + PAD, SIZE.y}.round();
        RECT(PILL, CHyprColor(0.25, 0.45, 0.85, 1.0), PILL.h / 2);
        drawTexture(ctx, l.badge, PILL.pos() + Vector2D{PAD / 2, 0.0});
    }
}

// Super+drag and friends must keep working on our controls; caps and num lock don't count.
eClick clickKind() {
    const auto MODS = g_pInputManager->getModsFromAllKBs();
    const auto HAS  = [&](auto m) { return (MODS & m) != Input::HL_MODIFIER_NONE; };
    const bool SHIFT = HAS(Input::HL_MODIFIER_SHIFT), CTRL = HAS(Input::HL_MODIFIER_CTRL), ALT = HAS(Input::HL_MODIFIER_ALT);
    if (HAS(Input::HL_MODIFIER_META) || SHIFT + CTRL + ALT > 1)
        return CLICK_IGNORE;
    return SHIFT ? CLICK_SWAP : CTRL ? CLICK_FULLSCREEN : ALT ? CLICK_POP : CLICK_TILE;
}

// ---- key guide, while the pointer is on a miniature

constexpr std::array<std::pair<const char*, const char*>, 5> HELP = {{
    {"Click", "tile"}, {"Shift", "swap with closest"}, {"Ctrl", "fullscreen"}, {"Alt", "pop out"}, {ICON_PEEK, "peek"}, // in the order of eClick
}};

struct SHelp {
    CBox         box; // global
    PHLWORKSPACE ws;
    int          current = -1;
    bool         operator==(const SHelp&) const = default;
} g_help;

std::map<std::string, SP<ITexture>> g_helpText;

void updateHelp() {
    SHelp now;
    if (g_hover.kind == HIT_MINI || g_hover.kind == HIT_PEEK || g_hover.kind == HIT_FULLSCREEN) {
        for (const auto* L : CEdgeTiling::s_all) {
            if (!L->findMini(g_hover.target.lock()))
                continue;
            const auto&  LAST = L->m_columns[g_hover.side].minis.back();
            const double Y    = LAST->slot.y + LAST->slot.h + 2 * GAP;
            const double H    = HELP.size() * HELP_LINE + 2 * LABEL_PAD;
            if (Y + H <= L->m_full.y + L->m_full.h)
                now = {CBox{LAST->label.box.x, Y, LAST->label.box.w, H}.round(), L->workspace(),
                       g_hover.kind == HIT_PEEK       ? 4 :
                           g_hover.kind == HIT_FULLSCREEN ? (int)CLICK_FULLSCREEN :
                                                            (int)clickKind()};
        }
    }
    if (now == g_help)
        return;
    for (const auto& b : {g_help.box, now.box}) {
        if (!b.empty())
            g_pHyprRenderer->damageBox(b.copy().expand(2));
    }
    g_help = now;
}

void drawHelp(CRenderContext& ctx, PHLMONITOR mon, PHLWORKSPACE ws) {
    if (g_help.ws != ws || g_help.box.empty())
        return;
    const double SCALE = mon->m_scale, PAD = LABEL_PAD * SCALE, LINE = HELP_LINE * SCALE, KEYW = 44 * SCALE;
    const CBox   BOX   = g_help.box.copy().translate(ws->m_renderOffset->value() - mon->m_position).scale(SCALE).round();

    const auto   RECT = [&](const CBox& box, CHyprColor color) {
        CRectPassElement::SRectData rect;
        rect.box   = box;
        rect.round = (int)std::round(5 * SCALE);
        rect.color = color;
        g_pHyprRenderer->addPassElement(ctx, makeUnique<CRectPassElement>(rect));
    };
    const auto TEXT = [&](const char* text, bool key, bool current, double x, double y, double width) {
        const int PX  = (int)std::round(11 * SCALE);
        auto&     tex = g_helpText[std::format("{}/{}/{}/{}/{}", text, key, current, PX, (int)width)];
        if (!tex)
            tex = textOrIcon(text, PX, key || current ? CHyprColor(1, 1, 1, 1) : CHyprColor(0.74, 0.77, 0.83, 1), std::max(1, (int)width), key ? 700 : 400);
        if (tex)
            drawTexture(ctx, tex, {x, y + (LINE - tex->m_size.y) / 2});
    };

    RECT(BOX, CHyprColor(0.10, 0.11, 0.14, 0.88));
    for (size_t i = 0; i < HELP.size(); ++i) {
        const double Y   = BOX.y + PAD + i * LINE;
        const bool   CUR = (int)i == g_help.current;
        if (CUR)
            RECT(CBox{BOX.x + PAD / 2, Y, BOX.w - PAD, LINE}.round(), CHyprColor(0.25, 0.45, 0.85, 0.85));
        TEXT(HELP[i].first, true, CUR, BOX.x + PAD, Y, KEYW);
        TEXT(HELP[i].second, false, CUR, BOX.x + PAD + KEYW, Y, BOX.w - 2 * PAD - KEYW);
        if (i == CLICK_FULLSCREEN)
            TEXT(ICON_FULLSCREEN, true, CUR, BOX.x + BOX.w - PAD - 12 * SCALE, Y, KEYW);
    }
}

// ---- what shift+click would replace

struct SHint {
    CBox         box; // global
    PHLWORKSPACE ws;
    bool         operator==(const SHint&) const = default;
} g_hint;

void updateHint() {
    updateHelp();
    SHint now;
    if (g_hover.kind == HIT_MINI && clickKind() == CLICK_SWAP) {
        for (const auto* L : CEdgeTiling::s_all) {
            const auto M = L->findMini(g_hover.target.lock());
            const auto T = M ? L->closestTiled(M->slot) : nullptr;
            if (T)
                now = {fullBox(T->window()), L->workspace()};
        }
    }
    if (now == g_hint)
        return;
    for (const auto& b : {g_hint.box, now.box}) {
        if (!b.empty())
            g_pHyprRenderer->damageBox(b.copy().expand(4));
    }
    g_hint = now;
}

// Above all windows
void drawOverlays(CRenderContext& ctx, PHLMONITOR mon) {
    if (ctx.m_renderingSnapshot)
        return;
    for (const auto& ws : {mon->m_activeWorkspace, mon->m_activeSpecialWorkspace}) {
        const auto* L = CEdgeTiling::on(ws);
        if (!L || Fullscreen::controller()->hasFullscreen(ws))
            continue;

        if (g_hint.ws == ws) {
            const CBox B    = g_hint.box.copy().translate(ws->m_renderOffset->value() - mon->m_position).scale(mon->m_scale).round();
            const double LINE = std::round(3 * mon->m_scale);
            const auto RECT = [&](const CBox& box, double alpha) {
                CRectPassElement::SRectData rect;
                rect.box   = box;
                rect.color = CHyprColor(0.30, 0.50, 0.95, alpha);
                g_pHyprRenderer->addPassElement(ctx, makeUnique<CRectPassElement>(rect));
            };
            RECT(B, 0.22);
            RECT({B.x, B.y, B.w, LINE}, 1);
            RECT({B.x, B.y + B.h - LINE, B.w, LINE}, 1);
            RECT({B.x, B.y + LINE, LINE, B.h - 2 * LINE}, 1);
            RECT({B.x + B.w - LINE, B.y + LINE, LINE, B.h - 2 * LINE}, 1);
        }

        // It was drawn already, but below the other windows
        if (const auto M = L->peeked()) {
            if (const auto W = M->view->window.lock(); W && W->mapped() && !W->isHidden())
                g_pHyprRenderer->renderWindow(ctx, W, mon, W->presentation().renderPresentation(), Time::steadyNow(), true, RENDER_PASS_MAIN);
        }
    }
}

void onRender(const Event::SRenderStageEvent& e) {
    if (e.stage == RENDER_POST_WINDOWS)
        g_inWindows = false;
    if (!e.context || !e.monitor)
        return;
    auto& ctx = e.context->get();
    if (e.stage == RENDER_POST_WINDOWS) {
        drawOverlays(ctx, e.monitor);
        return;
    }

    if (e.stage == RENDER_PRE_WINDOWS) {
        g_inWindows = true;
        g_drawn.clear();
        for (const auto& ws : {e.monitor->m_activeWorkspace, e.monitor->m_activeSpecialWorkspace}) {
            const auto* L = CEdgeTiling::on(ws);
            if (!L || Fullscreen::controller()->hasFullscreen(ws))
                continue;
            for (const auto& t : L->tabs()) {
                if (t.outside)
                    drawTab(ctx, e.monitor, t);
            }
            drawHelp(ctx, e.monitor, ws);
            for (const auto& c : L->m_columns) {
                if (c.minis.empty())
                    continue;
                for (const auto& m : c.minis) {
                    drawLabel(ctx, e.monitor, m->label, ws->m_renderOffset->value());
                    for (const auto KIND : {HIT_PEEK, HIT_FULLSCREEN}) {
                        const CBox ICON = CEdgeTiling::iconBox(*m, KIND);
                        const CBox B    = CBox{ICON.middle() - Vector2D{9, 9}, {18, 18}}.round();
                        drawButton(ctx, e.monitor, B, ws->m_renderOffset->value(), KIND == HIT_PEEK ? ICON_PEEK : ICON_FULLSCREEN, hovered(KIND, ICON),
                                   KIND == HIT_PEEK && L->peeked() == m, 12);
                    }
                }
                for (size_t i = 0; i < SCALES.size(); ++i) {
                    const CBox B = CEdgeTiling::scaleBox(c, i);
                    drawButton(ctx, e.monitor, B, ws->m_renderOffset->value(), LABELS[i], hovered(HIT_SCALE, B), std::abs(c.scale - SCALES[i]) < 0.001);
                }
            }
        }
        return;
    }

    // Right after each window, so that anything stacked above it covers its tabs as well
    if (e.stage != RENDER_POST_WINDOW || !g_inWindows || ctx.m_renderingSnapshot)
        return;
    const auto W = ctx.m_data.currentWindow.lock();
    if (!W || !W->m_workspace || W->isFloating() || !g_drawn.insert(W.get()).second)
        return;
    const auto* L = CEdgeTiling::on(W->m_workspace);
    if (!L || !L->tiled(W->layoutTarget()))
        return;
    for (const auto& t : L->tabs()) {
        if (!t.outside && t.window == W)
            drawTab(ctx, e.monitor, t);
    }
}

// ---------------------------------------------------------------- input

std::vector<CHyprSignalListener> g_listeners;
std::vector<uint32_t>            g_swallowed; // buttons whose release must be swallowed too
int                              g_held = 0;

std::pair<CEdgeTiling*, SHit> underCursor() {
    if (g_layoutManager->dragController()->target() || PROTO::data->dndActive() || g_pSeatManager->m_seatGrab)
        return {};

    const Vector2D POS = g_pInputManager->getMouseCoordsInternal();
    const auto     MON = State::monitorState()->query().vec(POS).run();
    if (!MON)
        return {};

    const auto WS = MON->m_activeSpecialWorkspace ? MON->m_activeSpecialWorkspace : MON->m_activeWorkspace;
    auto*      L  = CEdgeTiling::on(WS);
    if (!L || Fullscreen::controller()->hasFullscreen(WS))
        return {};

    const SHit H = L->hit(POS);
    if (H.kind == HIT_NONE)
        return {};

    // anything stacked above the tiled windows wins
    Vector2D   local;
    PHLLS      ls;
    const auto TEST = Desktop::viewState()->hitTest();
    if (TEST.layerPopupSurfaceAt(POS, MON, &local, &ls) || TEST.layerSurfaceAt(POS, &MON->m_layerSurfaceLayers[3], &local, &ls) ||
        TEST.layerSurfaceAt(POS, &MON->m_layerSurfaceLayers[2], &local, &ls))
        return {};
    const auto W = TEST.windowAt(POS, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
    if (W && (W->isFloating() || W->hasPopupAt(POS)))
        return {};
    return {L, H};
}

void setHover(const SHit& h) {
    if (g_hover == h)
        return;
    for (const auto& b : {g_hover, h}) {
        if (b.kind == HIT_SEND || b.kind == HIT_SCALE || b.kind == HIT_PEEK || b.kind == HIT_FULLSCREEN)
            g_pHyprRenderer->damageBox(b.box.copy().expand(2));
    }
    g_hover = h;
    updateHint();
}

void onMove(Event::SCallbackInfo& info) {
    if (info.cancelled || g_held > 0)
        return;
    for (auto* L : CEdgeTiling::s_all)
        L->leavePeek(g_pInputManager->getMouseCoordsInternal());

    const auto H = underCursor().second;
    setHover(H);
    updateHint();
    if (H.kind == HIT_NONE)
        return;

    // The window below must not see the pointer while it is on our controls.
    info.cancelled = true;
    g_pSeatManager->setPointerFocus(nullptr, {});
    g_pHyprRenderer->setCursorFromName("pointer");
    const auto MON = State::monitorState()->query().vec(g_pInputManager->getMouseCoordsInternal()).run();
    if (MON && Pointer::mgr()->softwareLockedFor(MON))
        MON->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_CURSOR_MOVE);
}

void onButton(const IPointer::SButtonEvent& e, Event::SCallbackInfo& info) {
    if (e.state == WL_POINTER_BUTTON_STATE_RELEASED) {
        if (std::erase(g_swallowed, e.button))
            info.cancelled = true;
        else
            g_held = std::max(0, g_held - 1);
        return;
    }

    const auto CLICK = clickKind();
    if (!info.cancelled && e.button == BTN_LEFT && g_held == 0 && CLICK != CLICK_IGNORE) {
        const auto [L, H] = underCursor();
        if (L && (H.kind == HIT_MINI || CLICK == CLICK_TILE)) { // modifiers only mean something on miniatures
            info.cancelled = true;
            g_swallowed.push_back(e.button);
            setHover({});
            L->act(H, CLICK);
            return;
        }
    }
    g_held++;
}

// ---------------------------------------------------------------- agents

int              g_inotify       = -1;
wl_event_source* g_inotifySource = nullptr;

int onAgentFiles(int fd, uint32_t, void*) {
    alignas(inotify_event) char buf[4096];
    while (read(fd, buf, sizeof(buf)) > 0) {}
    for (const auto* L : CEdgeTiling::s_all) {
        for (const auto& c : L->m_columns) {
            for (const auto& m : c.minis) {
                m->label.stale = true;
                if (const auto WS = L->workspace(); WS && WS->visible())
                    g_pHyprRenderer->damageBox(m->label.box);
            }
        }
    }
    return 0;
}

void watchAgents() {
    g_inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_inotify < 0)
        return;
    for (const auto& dir : labels::agentDirs())
        inotify_add_watch(g_inotify, dir.c_str(), IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_CLOSE_WRITE | IN_ONLYDIR);
    g_inotifySource = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, g_inotify, WL_EVENT_READABLE, onAgentFiles, nullptr);
}

void unwatchAgents() {
    if (g_inotifySource)
        wl_event_source_remove(g_inotifySource);
    if (g_inotify >= 0)
        close(g_inotify);
    g_inotifySource = nullptr;
    g_inotify       = -1;
}

// ---------------------------------------------------------------- parked windows across plugin updates

std::string parkedFile() {
    return g_pCompositor->m_instancePath + "/edgescale";
}

void saveParked() {
    std::ofstream f(parkedFile());
    for (const auto& [id, p] : g_parked)
        f << std::format("{} {} {} {} {} {} {} {}\n", id, p.side, p.scale, p.order, p.size.x, p.size.y, p.stamp, p.ws);
}

void loadParked() {
    std::ifstream f(parkedFile());
    uint64_t      id;
    for (SParked p; f >> id >> p.side >> p.scale >> p.order >> p.size.x >> p.size.y >> p.stamp && std::getline(f >> std::ws, p.ws);) {
        if ((p.side == LEFT || p.side == RIGHT) && p.scale >= 0.05 && p.scale <= 1 && p.size.x >= 1 && p.size.y >= 1)
            g_parked[id] = p;
    }
    f.close();
    std::error_code ec;
    std::filesystem::remove(parkedFile(), ec);
}

} // namespace

// ---------------------------------------------------------------- plugin

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    g_handle = handle;

    if (std::string{__hyprland_api_get_hash()} != __hyprland_api_get_client_hash()) {
        HyprlandAPI::addNotification(handle, "[edgescale] Built for another Hyprland version, please rebuild", CHyprColor{1.0, 0.2, 0.2, 1.0}, 8000);
        throw std::runtime_error("[edgescale] version mismatch");
    }

    g_cfgScale = makeShared<Config::Values::CStringValue>("plugin:edgescale:scale", "initial scale of the edge columns", "0.25");
    HyprlandAPI::addConfigValueV2(handle, g_cfgScale);

    auto& ev = Event::bus()->m_events;
    g_listeners.emplace_back(ev.input.mouse.move.listen([](const Vector2D&, Event::SCallbackInfo& i) { onMove(i); }));
    g_listeners.emplace_back(ev.input.mouse.button.listen([](const IPointer::SButtonEvent& e, Event::SCallbackInfo& i) { onButton(e, i); }));
    // Modifiers only change after this event, so look at them on the next frame
    g_listeners.emplace_back(ev.input.keyboard.key.listen([](const IKeyboard::SKeyEvent&, Event::SCallbackInfo&) {
        if (g_hover.kind == HIT_MINI)
            g_pHyprRenderer->damageBox(g_hover.box);
    }));
    g_listeners.emplace_back(ev.render.stage.listen([](const Event::SRenderStageEvent& e) { onRender(e); }));
    g_listeners.emplace_back(ev.render.preChecks.listen([](PHLMONITOR mon) {
        if (mon) {
            if (auto* L = CEdgeTiling::on(mon->m_activeWorkspace))
                L->refocus();
            damageTabs(mon);
            refreshLabels(mon);
        }
        updateHint();
        for (const auto& v : std::exchange(g_relisten, {})) {
            if (const auto V = v.lock())
                V->listenCommits();
        }
    }));
    g_listeners.emplace_back(ev.window.fullscreen.listen([](PHLWINDOW w) {
        if (auto* L = CEdgeTiling::on(w->m_workspace))
            L->onFullscreen(w);
    }));
    g_listeners.emplace_back(ev.window.title.listen([](PHLWINDOW w) {
        const auto* L = CEdgeTiling::on(w->m_workspace);
        if (const auto M = L ? L->findMini(w->layoutTarget()) : nullptr) {
            M->label.stale = true;
            g_pHyprRenderer->damageBox(M->label.box);
        }
    }));
    g_listeners.emplace_back(ev.window.open.listen([](PHLWINDOW w) { w->m_ruleApplicator->noAnim().unset(Desktop::Types::PRIORITY_LAYOUT); }));
    // The fade-out snapshot is always drawn at the real (full) size, so miniatures just vanish.
    g_listeners.emplace_back(ev.window.close.listen([](PHLWINDOW w) {
        const auto* L = CEdgeTiling::on(w->m_workspace);
        if (L && L->isMini(w->layoutTarget()))
            w->m_ruleApplicator->noAnim().set(true, Desktop::Types::PRIORITY_LAYOUT);
    }));

    loadParked();

    if (!HyprlandAPI::addTiledAlgo(handle, "edgescale", &typeid(CEdgeTiling), [] { return makeUnique<CEdgeTiling>(); }))
        throw std::runtime_error("[edgescale] could not register layout");

    watchAgents();

    return {"edgescale", "Send tiled windows to the screen edges as live miniatures", "local", "0.13"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    unwatchAgents();
    g_listeners.clear();
    g_hint = {};
    g_help = {};
    g_helpText.clear();
    HyprlandAPI::removeAlgo(g_handle, "edgescale"); // moves all windows out
    saveParked();
    for (const auto& w : Desktop::windowState()->windows()) {
        if (w)
            dropTransformer(w);
    }
    g_relisten.clear();
    g_labels.clear();
    g_tabBoxes.clear();
}
