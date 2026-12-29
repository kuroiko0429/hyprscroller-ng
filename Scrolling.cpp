#include "Scrolling.hpp"

#include <algorithm>
#include <cmath>

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/helpers/time/Timer.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/layout/algorithm/Algorithm.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/helpers/MiscFunctions.hpp>
#include <hyprland/src/macros.hpp>
#include <hyprland/src/pointer/PointerManager.hpp>
#include <hyprland/src/state/workspace/State.hpp>
#include <hyprland/src/state/workspace/Resolver.hpp>
#include <hyprland/src/desktop/state/GlobalWindowController.hpp>

#include <hyprutils/string/VarList.hpp>
#include <hyprutils/string/ConstVarList.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>
using namespace Hyprutils::String;
using namespace Hyprutils::Utils;

constexpr float MIN_COLUMN_WIDTH = 0.05F;
constexpr float MAX_COLUMN_WIDTH = 1.F;
constexpr float MIN_ROW_HEIGHT   = 0.1F;
constexpr float MAX_ROW_HEIGHT   = 1.F;

// set by togglefit, dropped on config reload. The config value itself is not ours to write.
static std::optional<int> g_fitOverride;

// the column being carried to another workspace by movecoltoworkspace
static std::vector<PHLWINDOW> g_carriedWindows;
static WP<SColumnData>        g_carriedColumn;
static float                  g_carriedWidth = 0.F;

static int fitMethod() {
    static const auto PFITMETHOD = CConfigValue<Hyprlang::INT>("plugin:hyprscrolling:focus_fit_method");
    return g_fitOverride.value_or(*PFITMETHOD);
}

//
void SColumnData::add(SP<Layout::ITarget> t) {
    for (auto& wd : windowDatas) {
        wd->windowSize *= (float)windowDatas.size() / (float)(windowDatas.size() + 1);
    }

    windowDatas.emplace_back(makeShared<SScrollingWindowData>(t, self.lock(), 1.F / (float)(windowDatas.size() + 1)));
}

void SColumnData::add(SP<Layout::ITarget> t, int after) {
    for (auto& wd : windowDatas) {
        wd->windowSize *= (float)windowDatas.size() / (float)(windowDatas.size() + 1);
    }

    windowDatas.insert(windowDatas.begin() + after + 1, makeShared<SScrollingWindowData>(t, self.lock(), 1.F / (float)(windowDatas.size() + 1)));
}

void SColumnData::add(SP<SScrollingWindowData> w) {
    for (auto& wd : windowDatas) {
        wd->windowSize *= (float)windowDatas.size() / (float)(windowDatas.size() + 1);
    }

    windowDatas.emplace_back(w);
    w->column     = self;
    w->windowSize = 1.F / (float)(windowDatas.size());
}

void SColumnData::add(SP<SScrollingWindowData> w, int after) {
    for (auto& wd : windowDatas) {
        wd->windowSize *= (float)windowDatas.size() / (float)(windowDatas.size() + 1);
    }

    windowDatas.insert(windowDatas.begin() + after + 1, w);
    w->column     = self;
    w->windowSize = 1.F / (float)(windowDatas.size());
}

size_t SColumnData::idxForHeight(float y) {
    for (size_t i = 0; i < windowDatas.size(); ++i) {
        if (windowDatas[i]->layoutBox.y < y)
            continue;
        return i > 0 ? i - 1 : 0;
    }
    return windowDatas.size() > 0 ? windowDatas.size() - 1 : 0;
}

void SColumnData::remove(SP<Layout::ITarget> t) {
    const auto SIZE_BEFORE = windowDatas.size();
    std::erase_if(windowDatas, [&t](const auto& e) { return e->target.lock() == t; });

    if (SIZE_BEFORE == windowDatas.size() && SIZE_BEFORE > 0)
        return;

    float newMaxSize = 0.F;
    for (auto& wd : windowDatas) {
        newMaxSize += wd->windowSize;
    }

    for (auto& wd : windowDatas) {
        wd->windowSize *= 1.F / newMaxSize;
    }
}

void SColumnData::up(SP<SScrollingWindowData> w) {
    for (size_t i = 1; i < windowDatas.size(); ++i) {
        if (windowDatas[i] != w)
            continue;

        std::swap(windowDatas[i], windowDatas[i - 1]);
        break;
    }
}

void SColumnData::down(SP<SScrollingWindowData> w) {
    if (windowDatas.size() < 2)
        return;
    for (size_t i = 0; i < windowDatas.size() - 1; ++i) {
        if (windowDatas[i] != w)
            continue;

        std::swap(windowDatas[i], windowDatas[i + 1]);
        break;
    }
}

SP<SScrollingWindowData> SColumnData::next(SP<SScrollingWindowData> w) {
    if (windowDatas.size() < 2)
        return nullptr;
    for (size_t i = 0; i < windowDatas.size() - 1; ++i) {
        if (windowDatas[i] != w)
            continue;

        return windowDatas[i + 1];
    }

    return nullptr;
}

SP<SScrollingWindowData> SColumnData::prev(SP<SScrollingWindowData> w) {
    for (size_t i = 1; i < windowDatas.size(); ++i) {
        if (windowDatas[i] != w)
            continue;

        return windowDatas[i - 1];
    }

    return nullptr;
}

bool SColumnData::has(SP<Layout::ITarget> t) {
    return std::ranges::find_if(windowDatas, [t](const auto& e) { return e->target.lock() == t; }) != windowDatas.end();
}

SP<SColumnData> SScrollingLayoutData::add() {
    auto col       = columns.emplace_back(makeShared<SColumnData>(layout));
    col->self      = col;
    col->columnWidth = layout->defaultColumnWidth();
    return col;
}

SP<SColumnData> SScrollingLayoutData::add(int after) {
    auto col       = makeShared<SColumnData>(layout);
    col->self      = col;
    col->columnWidth = layout->defaultColumnWidth();
    columns.insert(columns.begin() + after + 1, col);
    return col;
}

SP<SColumnData> SScrollingLayoutData::addFirst() {
    auto col         = makeShared<SColumnData>(layout);
    col->self        = col;
    col->columnWidth = layout->defaultColumnWidth();
    columns.insert(columns.begin(), col);
    return col;
}

int64_t SScrollingLayoutData::idx(SP<SColumnData> c) {
    for (size_t i = 0; i < columns.size(); ++i) {
        if (columns[i] == c)
            return i;
    }

    return -1;
}

void SScrollingLayoutData::remove(SP<SColumnData> c) {
    std::erase(columns, c);
}

SP<SColumnData> SScrollingLayoutData::next(SP<SColumnData> c) {
    for (size_t i = 0; i < columns.size(); ++i) {
        if (columns[i] != c)
            continue;

        if (i == columns.size() - 1)
            return nullptr;

        return columns[i + 1];
    }

    return nullptr;
}

SP<SColumnData> SScrollingLayoutData::prev(SP<SColumnData> c) {
    for (size_t i = 0; i < columns.size(); ++i) {
        if (columns[i] != c)
            continue;

        if (i == 0)
            return nullptr;

        return columns[i - 1];
    }

    return nullptr;
}

double SScrollingLayoutData::columnPx(SP<SColumnData> c) {
    static const auto PFSONONE     = CConfigValue<Hyprlang::INT>("plugin:hyprscrolling:fullscreen_on_one_column");
    static const auto PCOLLAPSED_W = CConfigValue<Hyprlang::INT>("plugin:hyprscrolling:collapsed_width");

    if (c->collapsed)
        return *PCOLLAPSED_W;

    const auto USABLE = layout->usableArea();
    return *PFSONONE && columns.size() == 1 && c->pinned == PIN_NONE ? USABLE.w : USABLE.w * c->columnWidth;
}

// width left for scrolling once the pinned columns took theirs
double SScrollingLayoutData::scrollWidth() {
    return std::max(layout->usableArea().w - pinnedWidthLeft() - pinnedWidthRight(), 0.0);
}

// position of an unpinned column in the scrollable strip
double SScrollingLayoutData::offsetOf(SP<SColumnData> c) {
    double left = 0;
    for (const auto& COL : columns) {
        if (COL == c)
            break;
        if (COL->pinned == PIN_NONE)
            left += columnPx(COL);
    }
    return left;
}

// what the view really starts at: a strip narrower than the viewport is centered
double SScrollingLayoutData::cameraLeft() {
    const double MAX   = maxWidth();
    const double WIDTH = scrollWidth();
    return MAX < WIDTH ? std::round((MAX - WIDTH) / 2.0) : leftOffset;
}

void SScrollingLayoutData::centerCol(SP<SColumnData> c) {
    if (!c || c->pinned != PIN_NONE)
        return;

    leftOffset = offsetOf(c) - (scrollWidth() - columnPx(c)) / 2.0;
}

void SScrollingLayoutData::fitCol(SP<SColumnData> c) {
    if (!c || c->pinned != PIN_NONE)
        return;

    const double LEFT = offsetOf(c);
    // a column wider than the viewport is aligned to its left edge
    leftOffset = std::min(std::max((double)leftOffset, LEFT - scrollWidth() + columnPx(c)), LEFT);
}

void SScrollingLayoutData::centerOrFitCol(SP<SColumnData> c) {
    if (fitMethod() == 1)
        fitCol(c);
    else
        centerCol(c);
}

// keep the view inside the strip, e.g. after pinning changed the viewport
void SScrollingLayoutData::clampOffset() {
    leftOffset = std::clamp((double)leftOffset, 0.0, std::max(maxWidth() - scrollWidth(), 0.0));
}

// resize the given columns so that together they fill the viewport, and show them
void SScrollingLayoutData::fitColumns(const std::vector<SP<SColumnData>>& cols) {
    const auto USABLE = layout->usableArea();
    if (cols.empty() || USABLE.w <= 0)
        return;

    // collapsed columns next to or between them stay on screen as strips
    double     available = scrollWidth();
    int64_t    first     = idx(cols.front());
    const auto LAST      = idx(cols.back());
    while (first > 0 && columns[first - 1]->pinned == PIN_NONE && columns[first - 1]->collapsed)
        first--;
    for (int64_t i = first; i <= LAST; ++i) {
        if (columns[i]->pinned == PIN_NONE && columns[i]->collapsed && std::ranges::find(cols, columns[i]) == cols.end())
            available -= columnPx(columns[i]);
    }

    const float SHARE = std::clamp((float)(available / USABLE.w / cols.size()), MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
    for (const auto& c : cols) {
        c->collapsed   = false;
        c->columnWidth = SHARE;
    }

    leftOffset = offsetOf(columns[first]);
}

SP<SColumnData> SScrollingLayoutData::atCenter() {
    double       right = -cameraLeft();
    const double WIDTH = scrollWidth();
    SP<SColumnData> last;

    for (const auto& COL : columns) {
        if (COL->pinned != PIN_NONE)
            continue;

        right += columnPx(COL);
        last = COL;

        if (right >= WIDTH / 2.0 - 2)
            break;
    }

    return last;
}

void SScrollingLayoutData::recalculate(bool forceInstant) {
    auto parent = layout->m_parent.lock();
    if (!parent || !parent->space()) {
        return;
    }

    const CBox   USABLE    = layout->usableArea();
    const auto   WORKAREA  = parent->space()->workArea();

    // Zen mode: only show the zen column (or focused column)
    if (layout->m_zenMode) {
        // follow the focused window, it may just have changed columns
        if (const auto FOCUSED = layout->dataForFocusedWindow(); FOCUSED && FOCUSED->column.lock())
            layout->m_zenColumn = FOCUSED->column.lock();

        SP<SColumnData> zenCol = layout->m_zenColumn;
        if (!zenCol || zenCol->windowDatas.empty()) {
            layout->m_zenMode = false;
            layout->m_zenColumn = nullptr;
        } else {
            // Render only the zen column at full width
            double currentTop = 0.0;
            for (const auto& WDATA : zenCol->windowDatas) {
                WDATA->layoutBox = CBox{0, currentTop, USABLE.w, WDATA->windowSize * USABLE.h}
                                       .translate(WORKAREA.pos());
                currentTop += WDATA->windowSize * USABLE.h;

                auto target = WDATA->target.lock();
                if (target) {
                    CBox box = WDATA->layoutBox;
                    box.round();
                    target->setPositionGlobal(box);
                    if (forceInstant) { target->warpPositionSize(); target->damageEntire(); }
                }
            }

            // Move all other columns off-screen
            for (const auto& COL : columns) {
                if (COL == zenCol)
                    continue;
                for (const auto& WDATA : COL->windowDatas) {
                    WDATA->layoutBox = CBox{-9999, -9999, 1, 1};
                    auto target = WDATA->target.lock();
                    if (target) {
                        target->setPositionGlobal(WDATA->layoutBox);
                        if (forceInstant) { target->warpPositionSize(); target->damageEntire(); }
                    }
                }
            }
            return;
        }
    }

    const double PINNED_L = pinnedWidthLeft();
    const double SCROLL_W = scrollWidth();
    const double CAMERA   = cameraLeft();

    // Render pinned-left columns first
    double pinnedLeftX = 0;
    for (const auto& COL : columns) {
        if (COL->pinned != PIN_LEFT)
            continue;

        const double ITEM_WIDTH = columnPx(COL);
        double       currentTop = 0.0;

        for (const auto& WDATA : COL->windowDatas) {
            WDATA->layoutBox = CBox{pinnedLeftX, currentTop, ITEM_WIDTH, WDATA->windowSize * USABLE.h}
                                   .translate(WORKAREA.pos());
            currentTop += WDATA->windowSize * USABLE.h;

            auto target = WDATA->target.lock();
            if (target) {
                CBox box = WDATA->layoutBox;
                box.round();
                target->setPositionGlobal(box);
                if (forceInstant) { target->warpPositionSize(); target->damageEntire(); }
            }
        }
        pinnedLeftX += ITEM_WIDTH;
    }

    // Render pinned-right columns
    double pinnedRightX = USABLE.w;
    for (int64_t i = (int64_t)columns.size() - 1; i >= 0; --i) {
        const auto& COL = columns[i];
        if (COL->pinned != PIN_RIGHT)
            continue;

        const double ITEM_WIDTH = columnPx(COL);
        pinnedRightX -= ITEM_WIDTH;
        double currentTop = 0.0;

        for (const auto& WDATA : COL->windowDatas) {
            WDATA->layoutBox = CBox{pinnedRightX, currentTop, ITEM_WIDTH, WDATA->windowSize * USABLE.h}
                                   .translate(WORKAREA.pos());
            currentTop += WDATA->windowSize * USABLE.h;

            auto target = WDATA->target.lock();
            if (target) {
                CBox box = WDATA->layoutBox;
                box.round();
                target->setPositionGlobal(box);
                if (forceInstant) { target->warpPositionSize(); target->damageEntire(); }
            }
        }
    }

    // Render scrollable (unpinned) columns
    double currentLeft = 0;
    for (size_t i = 0; i < columns.size(); ++i) {
        const auto&  COL = columns[i];
        if (COL->pinned != PIN_NONE)
            continue;

        double       currentTop = 0.0;
        const double ITEM_WIDTH = columnPx(COL);

        for (const auto& WDATA : COL->windowDatas) {
            WDATA->layoutBox = CBox{currentLeft, currentTop, ITEM_WIDTH, WDATA->windowSize * USABLE.h}
                                   .translate(WORKAREA.pos() + Vector2D{PINNED_L - CAMERA, 0.0});

            currentTop += WDATA->windowSize * USABLE.h;

            auto target = WDATA->target.lock();
            if (target) {
                CBox box = WDATA->layoutBox;
                box.round();
                target->setPositionGlobal(box);

                if (forceInstant) {
                    target->warpPositionSize();
                    target->damageEntire();
                }
            }
        }

        currentLeft += ITEM_WIDTH;
        if (std::abs(currentLeft - SCROLL_W) < 0.5)
            currentLeft++;
    }
}

double SScrollingLayoutData::maxWidth() {
    double width = 0;
    for (const auto& COL : columns) {
        if (COL->pinned == PIN_NONE)
            width += columnPx(COL);
    }
    return width;
}

double SScrollingLayoutData::pinnedWidthLeft() {
    double w = 0;
    for (const auto& COL : columns) {
        if (COL->pinned == PIN_LEFT)
            w += columnPx(COL);
    }
    return w;
}

double SScrollingLayoutData::pinnedWidthRight() {
    double w = 0;
    for (const auto& COL : columns) {
        if (COL->pinned == PIN_RIGHT)
            w += columnPx(COL);
    }
    return w;
}

bool SScrollingLayoutData::visible(SP<SColumnData> c) {
    if (!c || c->pinned != PIN_NONE)
        return false;

    const double LEFT   = offsetOf(c);
    const double CAMERA = cameraLeft();
    // half a pixel of slack so a neighbour that only touches the edge does not count
    return LEFT < CAMERA + scrollWidth() - 0.5 && LEFT + columnPx(c) > CAMERA + 0.5;
}

// ======================
// CScrollingLayout
// ======================

CScrollingLayout::CScrollingLayout() {
    m_scrollingData = makeShared<SScrollingLayoutData>(this);
    m_scrollingData->self = m_scrollingData;
}

CScrollingLayout::~CScrollingLayout() {
    m_configCallback.reset();
    m_focusCallback.reset();
}

static float sanitizeWidth(float width, float fallback) {
    return std::isfinite(width) ? std::clamp(width, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH) : fallback;
}

float CScrollingLayout::defaultColumnWidth() {
    static const auto PCOLWIDTH = CConfigValue<Hyprlang::FLOAT>("plugin:hyprscrolling:column_width");
    return sanitizeWidth(*PCOLWIDTH, 0.5F);
}

CBox CScrollingLayout::usableArea() {
    auto parent = m_parent.lock();
    if (!parent || !parent->space())
        return {};

    const auto WORKAREA = parent->space()->workArea();
    auto       ws       = parent->space()->workspace();
    if (!ws)
        return {};

    auto PMONITOR = ws->m_monitor.lock();
    if (!PMONITOR)
        return {};

    // Work area is in global coords; make it relative to monitor
    CBox result = WORKAREA;
    result.translate(-PMONITOR->m_position);
    return result;
}

void CScrollingLayout::parseConfig() {
    static const auto PCONFWIDTHS  = CConfigValue<Config::STRING>("plugin:hyprscrolling:explicit_column_widths");
    static const auto PAUTOWIDTHS  = CConfigValue<Config::STRING>("plugin:hyprscrolling:auto_width_rules");

    m_config.configuredWidths.clear();
    const std::string WIDTHS = *PCONFWIDTHS;
    CConstVarList     widths(WIDTHS, 0, ',');
    for (auto& w : widths) {
        try {
            const float WIDTH = std::stof(std::string{w});
            if (std::isfinite(WIDTH))
                m_config.configuredWidths.emplace_back(std::clamp(WIDTH, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH));
        } catch (...) { ; }
    }
    if (m_config.configuredWidths.empty())
        m_config.configuredWidths = {0.333, 0.5, 0.667, 1.0};
    // +conf / -conf walk the list in order
    std::ranges::sort(m_config.configuredWidths);

    m_config.autoWidthRules.clear();
    const std::string RULES = *PAUTOWIDTHS;
    CConstVarList     rules(RULES, 0, ',');
    for (auto& r : rules) {
        std::string rule{r};
        auto        pos = rule.find(':');
        if (pos == std::string::npos)
            continue;
        std::string cls = rule.substr(0, pos);
        while (!cls.empty() && cls.front() == ' ') cls.erase(cls.begin());
        while (!cls.empty() && cls.back() == ' ') cls.pop_back();
        try {
            float val = std::stof(rule.substr(pos + 1));
            if (std::isfinite(val))
                m_config.autoWidthRules[cls] = std::clamp(val, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
        } catch (...) { ; }
    }
}

SP<SScrollingWindowData> CScrollingLayout::dataForFocusedWindow() {
    auto focusedWindow = Desktop::focusState()->window();
    if (!focusedWindow)
        return nullptr;

    auto parent = m_parent.lock();
    if (!parent || !parent->space())
        return nullptr;

    for (auto& wt : parent->space()->targets()) {
        auto t = wt.lock();
        if (t && t->window() == focusedWindow)
            return dataFor(t);
    }
    return nullptr;
}

void CScrollingLayout::newTarget(SP<Layout::ITarget> target) {
    if (!target)
        return;

    if (!m_configCallback) {
        m_configCallback = Event::bus()->m_events.config.reloaded.listen([this]() {
            g_fitOverride.reset();
            parseConfig();
        });
        parseConfig();
    }

    if (!m_focusCallback)
        m_focusCallback = Event::bus()->m_events.window.active.listen([this](PHLWINDOW pWindow, Desktop::eFocusReason reason) { onWindowFocus(pWindow); });

    // a window arriving from movecoltoworkspace stays in one column
    const bool CARRIED = target->window() && std::ranges::find(g_carriedWindows, target->window()) != g_carriedWindows.end();
    if (CARRIED) {
        if (auto col = g_carriedColumn.lock(); col && col->layout == this) {
            col->add(target);
            m_scrollingData->recalculate();
            return;
        }
    }

    // Try to find the focused target for determining placement
    SP<Layout::ITarget> droppingOn = nullptr;
    auto                parent     = m_parent.lock();

    if (parent && parent->space()) {
        // Find the most recently focused target in this space
        for (auto& wt : parent->space()->targets()) {
            auto t = wt.lock();
            if (!t || t == target)
                continue;

            auto w = t->window();
            if (w && w == Desktop::focusState()->window()) {
                droppingOn = t;
                break;
            }
        }
    }

    SP<SScrollingWindowData> droppingData   = droppingOn ? dataFor(droppingOn) : nullptr;
    SP<SColumnData>          droppingColumn = droppingData ? droppingData->column.lock() : nullptr;

    const auto IDX = droppingColumn ? m_scrollingData->idx(droppingColumn) : -1;
    auto       col = IDX == -1 ? m_scrollingData->add() : m_scrollingData->add(IDX);
    col->add(target);

    if (CARRIED) {
        col->columnWidth = g_carriedWidth;
        g_carriedColumn  = col;
    } else
        col->columnWidth = autoWidthForTarget(target);

    if (m_zenMode)
        m_zenColumn = col;

    m_scrollingData->fitCol(col);
    m_scrollingData->recalculate();
}

void CScrollingLayout::onWindowFocus(PHLWINDOW pWindow) {
    if (!pWindow)
        return;

    auto parent = m_parent.lock();
    if (!parent || !parent->space())
        return;

    // Check this window belongs to our space
    auto ws = parent->space()->workspace();
    if (!ws || pWindow->m_workspace != ws)
        return;

    SP<SScrollingWindowData> WDATA;
    for (auto& wt : parent->space()->targets()) {
        auto t = wt.lock();
        if (t && t->window() == pWindow) {
            WDATA = dataFor(t);
            break;
        }
    }

    if (!WDATA || !WDATA->column.lock())
        return;

    const auto COL         = WDATA->column.lock();
    COL->lastFocusedWindow = WDATA;
    pushFocusHistory(WDATA->target.lock());

    // zen shows whichever column has the focus
    if (m_zenMode && m_zenColumn != COL) {
        m_zenColumn = COL;
        m_scrollingData->recalculate();
    }

    static const auto PFOLLOW_FOCUS       = CConfigValue<Hyprlang::INT>("plugin:hyprscrolling:follow_focus");
    static const auto PFOLLOW_DEBOUNCE_MS = CConfigValue<Hyprlang::INT>("plugin:hyprscrolling:follow_debounce_ms");

    if (!*PFOLLOW_FOCUS || m_debounceTimer.getMillis() < *PFOLLOW_DEBOUNCE_MS)
        return;

    m_scrollingData->centerOrFitCol(COL);
    m_scrollingData->recalculate();
    m_debounceTimer.reset();
}

void CScrollingLayout::movedTarget(SP<Layout::ITarget> target, std::optional<Vector2D> focalPoint) {
    newTarget(target);
}

void CScrollingLayout::removeTarget(SP<Layout::ITarget> target) {
    auto DATA = dataFor(target);

    if (!DATA)
        return;

    auto COL = DATA->column.lock();
    if (!COL)
        return;

    if (!m_scrollingData->next(COL) && COL->pinned == PIN_NONE && COL->windowDatas.size() == 1) {
        // move the view if the last column goes away
        m_scrollingData->leftOffset -= m_scrollingData->columnPx(COL);
    }

    COL->remove(target);

    // Remove empty columns
    if (COL->windowDatas.empty())
        m_scrollingData->remove(COL);

    // Ensure we don't leave extra space
    m_scrollingData->clampOffset();

    m_scrollingData->recalculate();
}

void CScrollingLayout::recalculate(Layout::eRecalculateReason reason) {
    m_scrollingData->recalculate();
}

void CScrollingLayout::resizeTarget(const Vector2D& delta, SP<Layout::ITarget> target, Layout::eRectCorner corner) {
    if (!target)
        return;

    const auto DATA = dataFor(target);

    if (!DATA || !DATA->column.lock())
        return;

    const auto USABLE        = usableArea();
    const auto DELTA_AS_PERC = delta / USABLE.size();

    const auto CURR_COLUMN = DATA->column.lock();
    const auto NEXT_COLUMN = m_scrollingData->next(CURR_COLUMN);
    const auto PREV_COLUMN = m_scrollingData->prev(CURR_COLUMN);

    switch (corner) {
        case Layout::CORNER_BOTTOMLEFT:
        case Layout::CORNER_TOPLEFT: {
            if (!PREV_COLUMN)
                break;

            PREV_COLUMN->columnWidth = std::clamp(PREV_COLUMN->columnWidth + (float)DELTA_AS_PERC.x, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
            CURR_COLUMN->columnWidth = std::clamp(CURR_COLUMN->columnWidth - (float)DELTA_AS_PERC.x, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
            break;
        }
        case Layout::CORNER_BOTTOMRIGHT:
        case Layout::CORNER_TOPRIGHT: {
            if (!NEXT_COLUMN)
                break;

            NEXT_COLUMN->columnWidth = std::clamp(NEXT_COLUMN->columnWidth - (float)DELTA_AS_PERC.x, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
            CURR_COLUMN->columnWidth = std::clamp(CURR_COLUMN->columnWidth + (float)DELTA_AS_PERC.x, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
            break;
        }

        default: CURR_COLUMN->columnWidth = std::clamp(CURR_COLUMN->columnWidth + (float)DELTA_AS_PERC.x, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH); break;
    }

    Vector2D modDelta = delta;

    if (DATA->column.lock()->windowDatas.size() > 1) {
        const auto CURR_WD = DATA;
        const auto NEXT_WD = DATA->column.lock()->next(DATA);
        const auto PREV_WD = DATA->column.lock()->prev(DATA);

        auto effectiveCorner = corner;
        if (effectiveCorner == Layout::CORNER_NONE) {
            if (!PREV_WD)
                effectiveCorner = Layout::CORNER_BOTTOMRIGHT;
            else {
                effectiveCorner = Layout::CORNER_TOPRIGHT;
                modDelta.y *= -1.0f;
            }
        }

        switch (effectiveCorner) {
            case Layout::CORNER_BOTTOMLEFT:
            case Layout::CORNER_BOTTOMRIGHT: {
                if (!NEXT_WD)
                    break;

                if (NEXT_WD->windowSize <= MIN_ROW_HEIGHT && delta.y >= 0)
                    break;

                float adjust = std::clamp((float)(delta.y / USABLE.h), (-CURR_WD->windowSize + MIN_ROW_HEIGHT), (NEXT_WD->windowSize - MIN_ROW_HEIGHT));

                NEXT_WD->windowSize = std::clamp(NEXT_WD->windowSize - adjust, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
                CURR_WD->windowSize = std::clamp(CURR_WD->windowSize + adjust, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
                break;
            }
            case Layout::CORNER_TOPLEFT:
            case Layout::CORNER_TOPRIGHT: {
                if (!PREV_WD)
                    break;

                if ((PREV_WD->windowSize <= MIN_ROW_HEIGHT && modDelta.y <= 0) || (CURR_WD->windowSize <= MIN_ROW_HEIGHT && delta.y >= 0))
                    break;

                float adjust = std::clamp((float)(modDelta.y / USABLE.h), -(PREV_WD->windowSize - MIN_ROW_HEIGHT), (CURR_WD->windowSize - MIN_ROW_HEIGHT));

                PREV_WD->windowSize = std::clamp(PREV_WD->windowSize + adjust, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
                CURR_WD->windowSize = std::clamp(CURR_WD->windowSize - adjust, MIN_ROW_HEIGHT, MAX_ROW_HEIGHT);
                break;
            }

            default: break;
        }
    }

    m_scrollingData->recalculate(true);
}

SP<Layout::ITarget> CScrollingLayout::getNextCandidate(SP<Layout::ITarget> old) {
    auto DATA = dataFor(old);
    if (!DATA)
        return nullptr;

    auto COL = DATA->column.lock();
    if (!COL)
        return nullptr;

    // Try next/prev in same column
    auto NEXT = COL->next(DATA);
    if (NEXT)
        return NEXT->target.lock();

    auto PREV = COL->prev(DATA);
    if (PREV)
        return PREV->target.lock();

    // Try adjacent columns
    auto NEXTCOL = m_scrollingData->next(COL);
    if (NEXTCOL && !NEXTCOL->windowDatas.empty())
        return NEXTCOL->windowDatas.front()->target.lock();

    auto PREVCOL = m_scrollingData->prev(COL);
    if (PREVCOL && !PREVCOL->windowDatas.empty())
        return PREVCOL->windowDatas.back()->target.lock();

    return nullptr;
}

void CScrollingLayout::focusTargetUpdate(SP<Layout::ITarget> target) {
    if (!target) {
        Desktop::focusState()->fullWindowFocus(PHLWINDOW{nullptr}, Desktop::FOCUS_REASON_OTHER);
        return;
    }

    auto w = target->window();
    if (!w) {
        Desktop::focusState()->fullWindowFocus(PHLWINDOW{nullptr}, Desktop::FOCUS_REASON_OTHER);
        return;
    }

    Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_OTHER);

    const auto WDATA = dataFor(target);
    if (WDATA) {
        if (auto col = WDATA->column.lock())
            col->lastFocusedWindow = WDATA;
    }
}

SP<SScrollingWindowData> CScrollingLayout::findBestNeighbor(SP<SScrollingWindowData> pCurrent, SP<SColumnData> pTargetCol) {
    if (!pCurrent || !pTargetCol || pTargetCol->windowDatas.empty())
        return nullptr;

    const double                          currentTop    = pCurrent->layoutBox.y;
    const double                          currentBottom = pCurrent->layoutBox.y + pCurrent->layoutBox.h;
    std::vector<SP<SScrollingWindowData>> overlappingWindows;
    for (const auto& candidate : pTargetCol->windowDatas) {
        const double candidateTop    = candidate->layoutBox.y;
        const double candidateBottom = candidate->layoutBox.y + candidate->layoutBox.h;
        const bool   overlaps        = (candidateTop < currentBottom) && (candidateBottom > currentTop);

        if (overlaps)
            overlappingWindows.emplace_back(candidate);
    }
    if (!overlappingWindows.empty()) {
        auto lastFocused = pTargetCol->lastFocusedWindow.lock();

        if (lastFocused) {
            auto it = std::ranges::find(overlappingWindows, lastFocused);
            if (it != overlappingWindows.end())
                return lastFocused;
        }

        auto topmost = std::ranges::min_element(overlappingWindows, std::less<>{}, [](const SP<SScrollingWindowData>& w) { return w->layoutBox.y; });
        return *topmost;
    }
    if (!pTargetCol->windowDatas.empty())
        return pTargetCol->windowDatas.front();
    return nullptr;
}

Config::ErrorResult CScrollingLayout::layoutMsg(const std::string_view& sv) {
    const std::string message{sv};

    const auto ARGS = CVarList(message, 0, ' ');
    if (ARGS[0] == "move") {
        if (ARGS[1] == "+col" || ARGS[1] == "col") {
            auto WDATA = dataForFocusedWindow();
            if (!WDATA)
                return {};

            const auto COL = m_scrollingData->next(WDATA->column.lock());
            if (!COL) {
                m_scrollingData->leftOffset = m_scrollingData->maxWidth();
                m_scrollingData->recalculate();
                focusTargetUpdate(nullptr);
                return {};
            }

            m_scrollingData->centerOrFitCol(COL);
            m_scrollingData->recalculate();

            auto target = COL->windowDatas.front()->target.lock();
            focusTargetUpdate(target);
            if (target && target->window())
                Pointer::mgr()->warpTo(target->window()->middle());

            return {};
        } else if (ARGS[1] == "-col") {
            auto WDATA = dataForFocusedWindow();

            if (!WDATA) {
                if (m_scrollingData->columns.size() > 0) {
                    m_scrollingData->centerOrFitCol(m_scrollingData->columns.back());
                    m_scrollingData->recalculate();
                    auto target = m_scrollingData->columns.back()->windowDatas.back()->target.lock();
                    focusTargetUpdate(target);
                    if (target && target->window())
                        Pointer::mgr()->warpTo(target->window()->middle());
                }

                return {};
            }

            const auto COL = m_scrollingData->prev(WDATA->column.lock());
            if (!COL)
                return {};

            m_scrollingData->centerOrFitCol(COL);
            m_scrollingData->recalculate();

            auto target = COL->windowDatas.back()->target.lock();
            focusTargetUpdate(target);
            if (target && target->window())
                Pointer::mgr()->warpTo(target->window()->middle());

            return {};
        }

        const auto PLUSMINUS = getPlusMinusKeywordResult(ARGS[1], 0);

        if (!PLUSMINUS.has_value())
            return {};

        m_scrollingData->leftOffset -= *PLUSMINUS;
        m_scrollingData->recalculate();

        const auto ATCENTER = m_scrollingData->atCenter();

        focusTargetUpdate(ATCENTER ? (*ATCENTER->windowDatas.begin())->target.lock() : nullptr);
    } else if (ARGS[0] == "colresize") {
        auto WDATA = dataForFocusedWindow();
        if (!WDATA)
            return {};

        if (ARGS[1] == "all") {
            float abs = 0;
            try {
                abs = std::stof(ARGS[2]);
            } catch (...) { return {}; }

            if (!std::isfinite(abs))
                return {};

            abs = std::clamp(abs, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);

            for (const auto& c : m_scrollingData->columns) {
                c->columnWidth = abs;
            }

            m_scrollingData->centerOrFitCol(WDATA->column.lock());
            m_scrollingData->recalculate();
            return {};
        }

        auto COL = WDATA->column.lock();
        CScopeGuard x([this, COL] {
            COL->columnWidth = std::clamp(COL->columnWidth, MIN_COLUMN_WIDTH, MAX_COLUMN_WIDTH);
            m_scrollingData->centerOrFitCol(COL);
            m_scrollingData->recalculate();
        });

        if (ARGS[1][0] == '+' || ARGS[1][0] == '-') {
            if (ARGS[1] == "+conf") {
                for (size_t i = 0; i < m_config.configuredWidths.size(); ++i) {
                    if (m_config.configuredWidths[i] > COL->columnWidth) {
                        COL->columnWidth = m_config.configuredWidths[i];
                        break;
                    }

                    if (i == m_config.configuredWidths.size() - 1)
                        COL->columnWidth = m_config.configuredWidths[0];
                }

                return {};
            } else if (ARGS[1] == "-conf") {
                if (m_config.configuredWidths.empty())
                    return {};

                for (size_t i = m_config.configuredWidths.size() - 1;; --i) {
                    if (m_config.configuredWidths[i] < COL->columnWidth) {
                        COL->columnWidth = m_config.configuredWidths[i];
                        break;
                    }

                    if (i == 0) {
                        COL->columnWidth = m_config.configuredWidths.back();
                        break;
                    }
                }

                return {};
            }

            const auto PLUSMINUS = getPlusMinusKeywordResult(ARGS[1], 0);

            if (!PLUSMINUS.has_value())
                return {};

            COL->columnWidth += *PLUSMINUS;
        } else {
            float abs = 0;
            try {
                abs = std::stof(ARGS[1]);
            } catch (...) { return {}; }

            if (!std::isfinite(abs))
                return {};

            COL->columnWidth = abs;
        }
    } else if (ARGS[0] == "movewindowto") {
        auto WDATA = dataForFocusedWindow();
        if (WDATA)
            moveTargetTo(WDATA->target.lock(), Math::fromChar(ARGS[1][0]), false);
    } else if (ARGS[0] == "fit") {
        auto       WDATA   = dataForFocusedWindow();
        const auto CURRENT = WDATA ? WDATA->column.lock() : nullptr;

        const auto FITTABLE = [](const SP<SColumnData>& c) { return c->pinned == PIN_NONE && !c->collapsed; };

        std::vector<SP<SColumnData>> cols;

        if (ARGS[1] == "active") {
            if (CURRENT && CURRENT->pinned == PIN_NONE)
                cols.emplace_back(CURRENT);
        } else if (ARGS[1] == "all") {
            for (const auto& c : m_scrollingData->columns) {
                if (FITTABLE(c))
                    cols.emplace_back(c);
            }
        } else if (ARGS[1] == "toend" || ARGS[1] == "tobeg") {
            const auto AT = CURRENT ? m_scrollingData->idx(CURRENT) : -1;
            if (AT == -1)
                return {};

            for (int64_t i = 0; i < (int64_t)m_scrollingData->columns.size(); ++i) {
                if ((ARGS[1] == "toend" ? i >= AT : i <= AT) && FITTABLE(m_scrollingData->columns[i]))
                    cols.emplace_back(m_scrollingData->columns[i]);
            }
        } else if (ARGS[1] == "visible") {
            for (const auto& c : m_scrollingData->columns) {
                if (FITTABLE(c) && m_scrollingData->visible(c))
                    cols.emplace_back(c);
            }
        }

        m_scrollingData->fitColumns(cols);
        // a focused column left out of the fit (collapsed) must not end up off screen
        m_scrollingData->fitCol(CURRENT);
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "focus") {
        auto WDATA = dataForFocusedWindow();

        static const auto PNOFALLBACK = CConfigValue<Hyprlang::INT>("general:no_focus_fallback");

        if (!WDATA || ARGS[1].empty())
            return {};

        switch (ARGS[1][0]) {
            case 'u':
            case 't': {
                auto PREV = WDATA->column.lock()->prev(WDATA);
                if (!PREV) {
                    if (*PNOFALLBACK)
                        break;
                    else
                        PREV = WDATA->column.lock()->windowDatas.back();
                }

                focusTargetUpdate(PREV->target.lock());
                auto w = PREV->target.lock() ? PREV->target.lock()->window() : nullptr;
                if (w)
                    Pointer::mgr()->warpTo(w->middle());
                break;
            }

            case 'b':
            case 'd': {
                auto NEXT = WDATA->column.lock()->next(WDATA);
                if (!NEXT) {
                    if (*PNOFALLBACK)
                        break;
                    else
                        NEXT = WDATA->column.lock()->windowDatas.front();
                }

                focusTargetUpdate(NEXT->target.lock());
                auto w = NEXT->target.lock() ? NEXT->target.lock()->window() : nullptr;
                if (w)
                    Pointer::mgr()->warpTo(w->middle());
                break;
            }

            case 'l': {
                auto COL  = WDATA->column.lock();
                auto PREV = m_scrollingData->prev(COL);
                if (!PREV) {
                    if (*PNOFALLBACK) {
                        m_scrollingData->centerOrFitCol(COL);
                        m_scrollingData->recalculate();
                        auto w = WDATA->target.lock() ? WDATA->target.lock()->window() : nullptr;
                        if (w)
                            Pointer::mgr()->warpTo(w->middle());
                        break;
                    } else
                        PREV = m_scrollingData->columns.back();
                }

                auto pTargetWindowData = findBestNeighbor(WDATA, PREV);
                if (pTargetWindowData) {
                    focusTargetUpdate(pTargetWindowData->target.lock());
                    m_scrollingData->centerOrFitCol(PREV);
                    m_scrollingData->recalculate();
                    auto w = pTargetWindowData->target.lock() ? pTargetWindowData->target.lock()->window() : nullptr;
                    if (w)
                        Pointer::mgr()->warpTo(w->middle());
                }
                break;
            }

            case 'r': {
                auto COL  = WDATA->column.lock();
                auto NEXT = m_scrollingData->next(COL);
                if (!NEXT) {
                    if (*PNOFALLBACK) {
                        m_scrollingData->centerOrFitCol(COL);
                        m_scrollingData->recalculate();
                        auto w = WDATA->target.lock() ? WDATA->target.lock()->window() : nullptr;
                        if (w)
                            Pointer::mgr()->warpTo(w->middle());
                        break;
                    } else
                        NEXT = m_scrollingData->columns.front();
                }

                auto pTargetWindowData = findBestNeighbor(WDATA, NEXT);
                if (pTargetWindowData) {
                    focusTargetUpdate(pTargetWindowData->target.lock());
                    m_scrollingData->centerOrFitCol(NEXT);
                    m_scrollingData->recalculate();
                    auto w = pTargetWindowData->target.lock() ? pTargetWindowData->target.lock()->window() : nullptr;
                    if (w)
                        Pointer::mgr()->warpTo(w->middle());
                }
                break;
            }

            default: return {};
        }
    } else if (ARGS[0] == "promote") {
        auto WDATA = dataForFocusedWindow();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        // already on its own
        if (!COL || COL->windowDatas.size() < 2)
            return {};

        auto idx = m_scrollingData->idx(COL);
        auto col = idx == -1 ? m_scrollingData->add() : m_scrollingData->add(idx);

        COL->remove(WDATA->target.lock());
        col->add(WDATA);

        m_scrollingData->centerOrFitCol(col);
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "swapcol") {
        if (ARGS.size() < 2)
            return {};

        auto WDATA = dataForFocusedWindow();
        if (!WDATA)
            return {};

        const auto CURRENT_COL = WDATA->column.lock();
        if (!CURRENT_COL || m_scrollingData->columns.size() < 2)
            return {};

        const int64_t current_idx = m_scrollingData->idx(CURRENT_COL);
        const size_t  col_count   = m_scrollingData->columns.size();

        if (current_idx == -1)
            return {};

        const std::string& direction  = ARGS[1];
        int64_t            target_idx = -1;

        if (direction == "l")
            target_idx = (current_idx == 0) ? (col_count - 1) : (current_idx - 1);
        else if (direction == "r")
            target_idx = (current_idx == (int64_t)col_count - 1) ? 0 : (current_idx + 1);
        else
            return {};

        std::swap(m_scrollingData->columns[current_idx], m_scrollingData->columns[target_idx]);
        m_scrollingData->centerOrFitCol(CURRENT_COL);
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "togglefit") {
        g_fitOverride = fitMethod() ^ 1;

        auto       focusedData = dataForFocusedWindow();
        const auto COL         = focusedData && focusedData->column.lock() ? focusedData->column.lock() : m_scrollingData->atCenter();
        if (!COL || COL->pinned != PIN_NONE)
            return {};

        if (fitMethod() == 1) {
            // put the column against the right edge, without leaving empty space
            const double SCROLL_W  = m_scrollingData->scrollWidth();
            const double SCROLLMAX = std::max(m_scrollingData->maxWidth() - SCROLL_W, 0.0);
            m_scrollingData->leftOffset = std::clamp(m_scrollingData->offsetOf(COL) + m_scrollingData->columnPx(COL) - SCROLL_W, 0.0, SCROLLMAX);
        } else
            m_scrollingData->centerCol(COL);

        m_scrollingData->recalculate();
    } else if (ARGS[0] == "pin") {
        auto WDATA = dataForFocusedWindow();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL)
            return {};

        if (ARGS.size() < 2 || ARGS[1].empty())
            return {};

        if (ARGS[1] != "left" && ARGS[1] != "right")
            return {};

        COL->pinned = ARGS[1] == "left" ? PIN_LEFT : PIN_RIGHT;

        // keep the column order matching what is on screen, so focus and movement follow it
        m_scrollingData->remove(COL);
        if (COL->pinned == PIN_LEFT)
            m_scrollingData->columns.insert(m_scrollingData->columns.begin(), COL);
        else
            m_scrollingData->columns.emplace_back(COL);

        m_scrollingData->clampOffset();
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "unpin") {
        auto WDATA = dataForFocusedWindow();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL)
            return {};

        COL->pinned = PIN_NONE;
        m_scrollingData->centerOrFitCol(COL);
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "movecoltoworkspace") {
        if (ARGS.size() < 2 || ARGS[1].empty())
            return {};

        auto WDATA = dataForFocusedWindow();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL)
            return {};

        moveColToWorkspace(COL, ARGS[1]);
    } else if (ARGS[0] == "collapse") {
        auto WDATA = dataForFocusedWindow();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL || COL->collapsed)
            return {};

        COL->savedColumnWidth = COL->columnWidth;
        COL->collapsed = true;
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "expand") {
        auto WDATA = dataForFocusedWindow();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL || !COL->collapsed)
            return {};

        COL->collapsed = false;
        if (COL->savedColumnWidth > 0)
            COL->columnWidth = COL->savedColumnWidth;
        COL->savedColumnWidth = 0;
        m_scrollingData->centerOrFitCol(COL);
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "togglecollapse") {
        auto WDATA = dataForFocusedWindow();
        if (!WDATA)
            return {};

        auto COL = WDATA->column.lock();
        if (!COL)
            return {};

        if (COL->collapsed) {
            COL->collapsed = false;
            if (COL->savedColumnWidth > 0)
                COL->columnWidth = COL->savedColumnWidth;
            COL->savedColumnWidth = 0;
            m_scrollingData->centerOrFitCol(COL);
        } else {
            COL->savedColumnWidth = COL->columnWidth;
            COL->collapsed = true;
        }
        m_scrollingData->recalculate();
    } else if (ARGS[0] == "zen") {
        if (m_zenMode) {
            // Exit zen mode
            m_zenMode = false;
            m_zenColumn = nullptr;
            m_scrollingData->recalculate();
        } else {
            auto WDATA = dataForFocusedWindow();
            if (!WDATA)
                return {};

            auto COL = WDATA->column.lock();
            if (!COL)
                return {};

            m_zenMode = true;
            m_zenColumn = COL;
            m_scrollingData->recalculate();
        }
    } else if (ARGS[0] == "focusback") {
        stepFocusHistory(-1);
    } else if (ARGS[0] == "focusfwd") {
        stepFocusHistory(1);
    }
    return {};
}

std::optional<Vector2D> CScrollingLayout::predictSizeForNewTarget() {
    return std::nullopt;
}

void CScrollingLayout::swapTargets(SP<Layout::ITarget> a, SP<Layout::ITarget> b) {
    auto DATA1 = dataFor(a);
    auto DATA2 = dataFor(b);

    if (!DATA1 || !DATA2)
        return;

    std::swap(DATA1->target, DATA2->target);

    m_scrollingData->recalculate();
}

void CScrollingLayout::moveTargetInDirection(SP<Layout::ITarget> t, Math::eDirection dir, bool silent) {
    moveTargetTo(t, dir, silent);
}

void CScrollingLayout::moveTargetTo(SP<Layout::ITarget> t, Math::eDirection dir, bool silent) {
    const auto DATA = dataFor(t);

    if (!DATA)
        return;

    auto COL = DATA->column.lock();
    if (!COL)
        return;

    // alone in the outermost column: nowhere to go, and rebuilding the column would drop its width
    if (COL->windowDatas.size() == 1 && ((dir == Math::DIRECTION_LEFT && !m_scrollingData->prev(COL)) || (dir == Math::DIRECTION_RIGHT && !m_scrollingData->next(COL))))
        return;

    if (dir == Math::DIRECTION_LEFT) {
        const auto PREVCOL = m_scrollingData->prev(COL);

        COL->remove(t);
        if (COL->windowDatas.empty())
            m_scrollingData->remove(COL);

        if (!PREVCOL) {
            const auto NEWCOL = m_scrollingData->addFirst();
            NEWCOL->add(DATA);
            m_scrollingData->centerOrFitCol(NEWCOL);
        } else {
            if (PREVCOL->windowDatas.size() > 0)
                PREVCOL->add(DATA, PREVCOL->idxForHeight(g_pInputManager->getMouseCoordsInternal().y));
            else
                PREVCOL->add(DATA);
            m_scrollingData->centerOrFitCol(PREVCOL);
        }
    } else if (dir == Math::DIRECTION_RIGHT) {
        const auto NEXTCOL = m_scrollingData->next(COL);

        COL->remove(t);
        if (COL->windowDatas.empty())
            m_scrollingData->remove(COL);

        if (!NEXTCOL) {
            const auto NEWCOL = m_scrollingData->add();
            NEWCOL->add(DATA);
            m_scrollingData->centerOrFitCol(NEWCOL);
        } else {
            if (NEXTCOL->windowDatas.size() > 0)
                NEXTCOL->add(DATA, NEXTCOL->idxForHeight(g_pInputManager->getMouseCoordsInternal().y));
            else
                NEXTCOL->add(DATA);
            m_scrollingData->centerOrFitCol(NEXTCOL);
        }

    } else if (dir == Math::DIRECTION_UP)
        COL->up(DATA);
    else if (dir == Math::DIRECTION_DOWN)
        COL->down(DATA);

    m_scrollingData->recalculate();
    if (silent)
        return;

    focusTargetUpdate(t);
    auto w = t->window();
    if (w)
        Pointer::mgr()->warpTo(w->middle());
}

SP<SScrollingWindowData> CScrollingLayout::dataFor(SP<Layout::ITarget> t) {
    if (!t)
        return nullptr;

    for (const auto& c : m_scrollingData->columns) {
        for (const auto& d : c->windowDatas) {
            if (d->target.lock() == t)
                return d;
        }
    }

    return nullptr;
}

void CScrollingLayout::moveColToWorkspace(SP<SColumnData> col, const std::string& wsStr) {
    if (!col || col->windowDatas.empty())
        return;

    auto parent = m_parent.lock();
    if (!parent || !parent->space())
        return;

    auto CURRENTWS = parent->space()->workspace();
    if (!CURRENTWS)
        return;

    const auto MONITOR = CURRENTWS->m_monitor.lock();
    if (!MONITOR)
        return;

    // Resolve relative selectors against the column's monitor.
    const auto WSTARGET = State::Workspace::resolver()->getWorkspaceTargetFromString(wsStr, MONITOR);
    if (!WSTARGET.valid())
        return;

    // Get or create target workspace
    auto TARGETWS = State::Workspace::state()->find(WSTARGET);
    if (!TARGETWS) {
        TARGETWS = State::Workspace::state()->create(WSTARGET, MONITOR);
    }

    if (!TARGETWS || TARGETWS == CURRENTWS)
        return;

    // Collect all windows from the column
    std::vector<PHLWINDOW> windowsToMove;
    for (const auto& wd : col->windowDatas) {
        auto target = wd->target.lock();
        if (target && target->window())
            windowsToMove.push_back(target->window());
    }

    // Move each window to the target workspace
    g_carriedWindows = windowsToMove;
    g_carriedColumn.reset();
    g_carriedWidth = col->columnWidth;

    for (const auto& w : windowsToMove) {
        Desktop::globalWindowController()->moveWindowToWorkspace(w, TARGETWS);
    }

    g_carriedWindows.clear();
    g_carriedColumn.reset();
}

void CScrollingLayout::stepFocusHistory(int dir) {
    static const auto PFOCUSHIST = CConfigValue<Hyprlang::INT>("plugin:hyprscrolling:focus_history");
    if (!*PFOCUSHIST)
        return;

    int64_t next = m_focusHistoryIdx + dir;
    while (next >= 0 && next < (int64_t)m_focusHistory.size()) {
        const auto TARGET = m_focusHistory[next].lock();
        const auto WDATA  = dataFor(TARGET);

        if (!WDATA || !TARGET->window()) {
            // closed or moved away since: forget it and look further
            m_focusHistory.erase(m_focusHistory.begin() + next);
            if (dir < 0) {
                next--;
                m_focusHistoryIdx--;
            }
            continue;
        }

        m_focusHistoryIdx = next;
        if (TARGET->window() == Desktop::focusState()->window()) {
            next += dir;
            continue;
        }

        m_focusHistoryNavigating = true;
        m_scrollingData->centerOrFitCol(WDATA->column.lock());
        m_scrollingData->recalculate();
        Desktop::focusState()->fullWindowFocus(TARGET->window(), Desktop::FOCUS_REASON_OTHER);
        Pointer::mgr()->warpTo(TARGET->window()->middle());
        m_focusHistoryNavigating = false;
        return;
    }
}

void CScrollingLayout::pushFocusHistory(SP<Layout::ITarget> target) {
    static const auto PFOCUSHIST = CConfigValue<Hyprlang::INT>("plugin:hyprscrolling:focus_history");
    if (!*PFOCUSHIST || !target || m_focusHistoryNavigating)
        return;

    // refocusing the current entry must not drop the forward history
    if (m_focusHistoryIdx >= 0 && m_focusHistoryIdx < (int64_t)m_focusHistory.size() && m_focusHistory[m_focusHistoryIdx].lock() == target)
        return;

    // If we're not at the end of history, truncate forward history
    if (m_focusHistoryIdx >= 0 && m_focusHistoryIdx < (int64_t)m_focusHistory.size() - 1) {
        m_focusHistory.erase(m_focusHistory.begin() + m_focusHistoryIdx + 1, m_focusHistory.end());
    }

    // Don't push duplicates
    if (!m_focusHistory.empty()) {
        auto last = m_focusHistory.back().lock();
        if (last == target)
            return;
    }

    m_focusHistory.push_back(target);

    // Limit history size
    constexpr size_t MAX_HISTORY = 50;
    while (m_focusHistory.size() > MAX_HISTORY) {
        m_focusHistory.pop_front();
    }

    m_focusHistoryIdx = (int64_t)m_focusHistory.size() - 1;
}

float CScrollingLayout::autoWidthForTarget(SP<Layout::ITarget> target) {
    if (!target || m_config.autoWidthRules.empty())
        return defaultColumnWidth();

    auto w = target->window();
    if (!w)
        return defaultColumnWidth();

    // Check window class
    const auto& cls = w->metadata().appID();
    auto it = m_config.autoWidthRules.find(cls);
    if (it != m_config.autoWidthRules.end())
        return it->second;

    return defaultColumnWidth();
}
